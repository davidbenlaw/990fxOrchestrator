/*
 * ud3check.c : Ud3Check.efi, a UEFI Shell diagnostic to run AFTER Ud3P100Dxe.
 *
 * For every device that now has a large 64-bit prefetchable BAR above 4 GB it
 * reads a few words through that BAR, from inside the firmware, and reports:
 *   - whether the firmware's page tables map the address (adds a mapping if not)
 *   - what the read returned
 *   - whether the CPU northbridge logged a machine-check error (MC4_STATUS)
 * Last, it switches one device's memory decoding off, repeats one read to see
 * what an unclaimed address looks like on this chipset, and switches it back.
 *
 * Purpose: tell apart "the chipset path to the cards does not work" from
 * "the path works and the operating system objects to something else".
 *
 * It changes no BARs and no chipset registers. It may add identity page-table
 * entries for the tested addresses, and it clears MC4_STATUS if it finds an
 * error there after printing it.
 */
#include <Uefi.h>
#include <Protocol/PciRootBridgeIo.h>

static EFI_GUID gRbIoGuid = EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL_GUID;
static EFI_SYSTEM_TABLE *gST;
static EFI_BOOT_SERVICES *gBS;
static EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL *gRb;

#define MSR_MC4_STATUS 0x411u
#define MSR_MC4_ADDR   0x412u

void *memset(void *d, int c, UINTN n) { volatile unsigned char *p = d; while (n--) *p++ = (unsigned char)c; return d; }
void *memcpy(void *d, const void *s, UINTN n) { volatile unsigned char *p = d; const unsigned char *q = s; while (n--) *p++ = *q++; return d; }

/* ---------------------------------------------------------------- printing */
static void Out(const char *s) {
  CHAR16 b[100]; UINTN n = 0;
  while (*s) {
    if (*s == '\n') b[n++] = L'\r';
    b[n++] = (CHAR16)(unsigned char)*s++;
    if (n >= 96) { b[n] = 0; gST->ConOut->OutputString(gST->ConOut, b); n = 0; }
  }
  b[n] = 0;
  if (n) gST->ConOut->OutputString(gST->ConOut, b);
}
static void Hex(UINT64 v, int digits) {
  char b[17]; int i;
  for (i = 0; i < digits; i++) { unsigned n = (unsigned)((v >> (4 * (digits - 1 - i))) & 15); b[i] = (char)(n < 10 ? '0' + n : 'a' + n - 10); }
  b[digits] = 0; Out(b);
}

/* ---------------------------------------------------------------- cpu bits */
static UINT64 Rdmsr(UINT32 msr) { UINT32 lo, hi; __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr)); return ((UINT64)hi << 32) | lo; }
static void Wrmsr(UINT32 msr, UINT64 v) { __asm__ __volatile__("wrmsr" : : "c"(msr), "a"((UINT32)v), "d"((UINT32)(v >> 32))); }
static UINT64 ReadCr0(void) { UINT64 v; __asm__ __volatile__("mov %%cr0, %0" : "=r"(v)); return v; }
static void WriteCr0(UINT64 v) { __asm__ __volatile__("mov %0, %%cr0" : : "r"(v)); }
static UINT64 ReadCr3(void) { UINT64 v; __asm__ __volatile__("mov %%cr3, %0" : "=r"(v)); return v; }
static void WriteCr3(UINT64 v) { __asm__ __volatile__("mov %0, %%cr3" : : "r"(v)); }
static void Cpuid(UINT32 leaf, UINT32 *a, UINT32 *b, UINT32 *c, UINT32 *d) {
  __asm__ __volatile__("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "a"(leaf), "c"(0));
}

static BOOLEAN gIsAmd, gHas1G;

/* ---------------------------------------------------------------- pci */
static UINT32 Pci(UINT8 b, UINT8 d, UINT8 f, UINT8 off, int w) {
  UINT32 v = 0xFFFFFFFF;
  gRb->Pci.Read(gRb, w == 1 ? EfiPciWidthUint8 : (w == 2 ? EfiPciWidthUint16 : EfiPciWidthUint32), EFI_PCI_ADDRESS(b, d, f, off), 1, &v);
  return w == 1 ? (v & 0xFF) : (w == 2 ? (v & 0xFFFF) : v);
}
static void PciW16(UINT8 b, UINT8 d, UINT8 f, UINT8 off, UINT16 v) {
  gRb->Pci.Write(gRb, EfiPciWidthUint16, EFI_PCI_ADDRESS(b, d, f, off), 1, &v);
}

/* ---------------------------------------------------------------- paging */
#define PG_P  1ull
#define PG_RW 2ull
#define PG_PS 0x80ull
#define PG_ADDR 0x000FFFFFFFFFF000ull

static UINT64 *NewTable(void) {
  EFI_PHYSICAL_ADDRESS page = 0;
  if (EFI_ERROR(gBS->AllocatePages(AllocateAnyPages, EfiBootServicesData, 1, &page))) return NULL;
  memset((void *)(UINTN)page, 0, 4096);
  return (UINT64 *)(UINTN)page;
}

/* Write one page-table entry with write protection lifted, then flush. */
static void SetEntry(UINT64 *slot, UINT64 value) {
  UINT64 cr0 = ReadCr0();
  WriteCr0(cr0 & ~0x10000ull);
  *slot = value;
  WriteCr0(cr0);
  WriteCr3(ReadCr3());
}

/* 0 = already mapped, 1 = mapping added, -1 = cannot map */
static int EnsureMapped(UINT64 addr) {
  UINT64 *pml4 = (UINT64 *)(UINTN)(ReadCr3() & PG_ADDR);
  UINT64 *pdpt, *pd, *pt, *t;
  UINTN i4 = (addr >> 39) & 0x1FF, i3 = (addr >> 30) & 0x1FF, i2 = (addr >> 21) & 0x1FF, i1 = (addr >> 12) & 0x1FF;
  int added = 0;

  if (!(pml4[i4] & PG_P)) {
    if ((t = NewTable()) == NULL) return -1;
    SetEntry(&pml4[i4], (UINT64)(UINTN)t | PG_P | PG_RW);
    added = 1;
  }
  pdpt = (UINT64 *)(UINTN)(pml4[i4] & PG_ADDR);
  if (!(pdpt[i3] & PG_P)) {
    if (gHas1G) {
      SetEntry(&pdpt[i3], (addr & ~0x3FFFFFFFull) | PG_P | PG_RW | PG_PS);
      return 1;
    }
    if ((t = NewTable()) == NULL) return -1;
    SetEntry(&pdpt[i3], (UINT64)(UINTN)t | PG_P | PG_RW);
    added = 1;
  }
  if (pdpt[i3] & PG_PS) return added;
  pd = (UINT64 *)(UINTN)(pdpt[i3] & PG_ADDR);
  if (!(pd[i2] & PG_P)) {
    SetEntry(&pd[i2], (addr & ~0x1FFFFFull) | PG_P | PG_RW | PG_PS);
    return 1;
  }
  if (pd[i2] & PG_PS) return added;
  pt = (UINT64 *)(UINTN)(pd[i2] & PG_ADDR);
  if (!(pt[i1] & PG_P)) {
    SetEntry(&pt[i1], (addr & ~0xFFFull) | PG_P | PG_RW);
    return 1;
  }
  return added;
}

#ifdef UD3CHECK_TEST_UNMAP   /* emulator test only: drop the 1 GB mapping first */
static void TestUnmap(UINT64 addr) {
  UINT64 *pml4 = (UINT64 *)(UINTN)(ReadCr3() & PG_ADDR), *pdpt, cr0;
  if (!(pml4[(addr >> 39) & 0x1FF] & PG_P)) return;
  pdpt = (UINT64 *)(UINTN)(pml4[(addr >> 39) & 0x1FF] & PG_ADDR);
  cr0 = ReadCr0(); WriteCr0(cr0 & ~0x10000ull);
  pdpt[(addr >> 30) & 0x1FF] = 0;
  WriteCr0(cr0); WriteCr3(ReadCr3());
}
#endif

static UINT32 Mmio32(UINT64 addr) { return *(volatile UINT32 *)(UINTN)addr; }

/* Print and clear a pending northbridge machine-check record. */
static void ReportMc4(void) {
  UINT64 s;
  if (!gIsAmd) { Out(" mc4=n/a"); return; }
  s = Rdmsr(MSR_MC4_STATUS);
  if (!(s >> 63)) { Out(" mc4=none"); return; }
  Out(" MC4="); Hex(s, 16); Out(" addr="); Hex(Rdmsr(MSR_MC4_ADDR), 12);
  Wrmsr(MSR_MC4_STATUS, 0);
}

static int ReadVia(UINT64 addr) {
  int m;
#ifdef UD3CHECK_TEST_UNMAP
  TestUnmap(addr);
#endif
  m = EnsureMapped(addr);
  if (m >= 0 && EnsureMapped(addr + 0x1000) < 0) m = -1;
  Out("  "); Hex(addr, 10);
  Out(m == 0 ? " map=had" : (m == 1 ? " map=added" : " map=FAILED"));
  if (m < 0) { Out(" (not read)\n"); return 0; }
  Out(" r="); Hex(Mmio32(addr), 8);
  Out(" "); Hex(Mmio32(addr + 0x1000), 8);
  ReportMc4();
  Out("\n");
  return 1;
}

EFI_STATUS EFIAPI EfiMain(IN EFI_HANDLE h, IN EFI_SYSTEM_TABLE *st) {
  UINT32 a, b, c, d;
  UINT8 dev, fn, nf;
  UINT8 firstBus = 0;
  UINT64 firstAddr = 0;
  int found = 0;
  (void)h;

  gST = st; gBS = st->BootServices;
  if (EFI_ERROR(gBS->LocateProtocol(&gRbIoGuid, NULL, (VOID **)&gRb))) { Out("Ud3Check: no PCI root bridge protocol\n"); return EFI_SUCCESS; }

  Cpuid(0, &a, &b, &c, &d);
  gIsAmd = (b == 0x68747541 && d == 0x69746E65 && c == 0x444D4163);   /* AuthenticAMD */
  Cpuid(0x80000001, &a, &b, &c, &d);
  gHas1G = (d >> 26) & 1;

  Out("Ud3Check 0.3\n");
#ifndef UD3CHECK_TEST_UNMAP
  if (gIsAmd && (Pci(0, 0x18, 1, 0, 4) & 0xFFFF) == 0x1022) {
    Out("nb window1 base="); Hex(Pci(0, 0x18, 1, 0x88, 4), 8);
    Out(" limit="); Hex(Pci(0, 0x18, 1, 0x8C, 4), 8);
    Out(" gate="); Hex(Pci(0, 0, 0, 0x94, 4), 8);
    Out(" mc4 before:"); ReportMc4(); Out("\n");
  }
#endif

  for (dev = 0; dev < 32; dev++) {
    if ((Pci(0, dev, 0, 0, 4) & 0xFFFF) == 0xFFFF) continue;
    nf = (Pci(0, dev, 0, 0x0E, 1) & 0x80) ? 8 : 1;
    for (fn = 0; fn < nf; fn++) {
      UINT8 sec, off;
      UINT32 id;
      UINT16 cmd0 = 0;
      int shown = 0, switched = 0;
      if ((Pci(0, dev, fn, 0, 4) & 0xFFFF) == 0xFFFF) continue;
      if ((Pci(0, dev, fn, 0x0E, 1) & 0x7F) != 1) continue;
      sec = (UINT8)Pci(0, dev, fn, 0x19, 1);
      if (sec == 0) continue;
      id = Pci(sec, 0, 0, 0, 4);
      if ((id & 0xFFFF) == 0xFFFF) continue;
      for (off = 0x10; off <= 0x20; off += 4) {
        UINT32 lo = Pci(sec, 0, 0, off, 4), hi;
        UINT64 addr;
        if (lo & 1) continue;
        if ((lo & 6) != 4) continue;
        hi = Pci(sec, 0, 0, (UINT8)(off + 4), 4);
        addr = ((UINT64)hi << 32) | (lo & 0xFFFFFFF0u);
        off += 4;
        if (!(lo & 8) || hi == 0) continue;            /* only prefetchable BARs above 4 GB */
        if (!shown) {
          UINT32 bar0 = Pci(sec, 0, 0, 0x10, 4);
          cmd0 = (UINT16)Pci(sec, 0, 0, 4, 2);
          Hex(sec, 2); Out(":00.0 id="); Hex(id, 8); Out(" subsys="); Hex(Pci(sec, 0, 0, 0x2C, 4), 8);
          Out(" cmd="); Hex(cmd0, 4);
          if (!(cmd0 & 2)) {                       /* card is switched off: turn memory decode on for the reads */
            PciW16(sec, 0, 0, 4, (UINT16)(cmd0 | 2));
            switched = 1;
            Out(" (decode on for test)");
          }
          Out("\n  bar0="); Hex(bar0, 8); Out(" io="); Hex(Pci(sec, 0, 0, 0x24, 4), 8);
          if ((id & 0xFFFF) == 0x10DE && !(bar0 & 1) && (bar0 & 6) == 0 && (bar0 & 0xFFFFFFF0u)) {
            Out(" chipid="); Hex(Mmio32(bar0 & 0xFFFFFFF0u), 8); ReportMc4();
          } else {
            Out(" (bar0 not placed, chip id not read)");
          }
          Out("\n");
          shown = 1;
        }
        if (ReadVia(addr) && firstAddr == 0) { firstBus = sec; firstAddr = addr; }
        found++;
      }
      if (switched) PciW16(sec, 0, 0, 4, cmd0);    /* leave the card as we found it */
    }
  }

  if (!found) { Out("no device has a 64-bit prefetchable BAR above 4 GB (was the driver loaded?)\n"); return EFI_SUCCESS; }

  /* What does an address nobody claims look like here? */
  if (firstAddr == 0) {
    Out("no address could be mapped, unclaimed test skipped\n");
  } else {
    UINT16 cmd = (UINT16)Pci(firstBus, 0, 0, 4, 2);
    UINT32 r;
    Out("unclaimed test on "); Hex(firstBus, 2); Out(":00.0 (same address, decode off then on)\n");
    PciW16(firstBus, 0, 0, 4, (UINT16)(cmd & ~2));
    r = Mmio32(firstAddr);
    Out("  decode off r="); Hex(r, 8); ReportMc4(); Out("\n");
    PciW16(firstBus, 0, 0, 4, (UINT16)(cmd | 2));
    r = Mmio32(firstAddr);
    Out("  decode on  r="); Hex(r, 8); ReportMc4(); Out("\n");
    PciW16(firstBus, 0, 0, 4, cmd);
  }
  Out("Ud3Check done\n");
  return EFI_SUCCESS;
}
