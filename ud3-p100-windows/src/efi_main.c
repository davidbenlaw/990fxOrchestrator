/*
 * efi_main.c : UEFI glue for Ud3P100Dxe.
 *
 * Works two ways:
 *   1. Loaded from disk (UEFI Shell "load", or a boot manager's driver folder)
 *      after the firmware has enumerated PCI: does its work immediately and
 *      prints its log.
 *   2. Inserted into the BIOS image as a DXE driver: waits for ReadyToBoot (or
 *      LegacyBoot for CSM boots), then does its work.
 * In both cases it re-checks its registers at ExitBootServices, because
 * 990fxOrchestrator found that firmware can clear the northbridge window late.
 *
 * Build with -DUD3_DRYRUN for a variant that plans and logs but writes nothing.
 */
#include <Uefi.h>
#include <Protocol/PciRootBridgeIo.h>
#include "ud3core.h"

#define UD3_VERSION "Ud3P100Dxe 0.5"

static EFI_GUID gRbIoGuid = EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL_GUID;
static EFI_GUID gPciIoGuid = { 0x4cf5b200, 0x68b8, 0x4ca5, { 0x9e, 0xec, 0xb2, 0x3e, 0x3f, 0x50, 0x02, 0x9a } };
static EFI_GUID gReadyToBootGuid = { 0x7ce88fb3, 0x4bd7, 0x4679, { 0x87, 0xa8, 0xa8, 0xd8, 0xde, 0xe5, 0x0d, 0x2b } };
static EFI_GUID gLegacyBootGuid = { 0x2a571201, 0x4966, 0x47f6, { 0x8b, 0x86, 0xf3, 0x1e, 0x41, 0xf3, 0x2f, 0x10 } };
static EFI_GUID gAcpi20Guid = { 0x8868e871, 0xe4f1, 0x11d3, { 0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81 } };
static EFI_GUID gAcpi10Guid = { 0xeb9d2d30, 0x2d88, 0x11d3, { 0x9a, 0x16, 0x00, 0x90, 0x27, 0x3f, 0xc1, 0x4d } };
/* Log variable: Ud3P100Log-7d0f3c2a-5b1e-4c69-9a41-3e8d2f6b9c15 */
static EFI_GUID gLogGuid = { 0x7d0f3c2a, 0x5b1e, 0x4c69, { 0x9a, 0x41, 0x3e, 0x8d, 0x2f, 0x6b, 0x9c, 0x15 } };

static EFI_SYSTEM_TABLE *gST;
static EFI_BOOT_SERVICES *gBS;
static EFI_RUNTIME_SERVICES *gRT;
static EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL *gRb;

static UD3_STATE gState;
static BOOLEAN gAttempted;

#define LOG_MAX 8192
static char gLog[LOG_MAX];
static UINTN gLogLen;

/* The compiler may emit calls to these even with builtins disabled. */
void *memset(void *d, int c, UINTN n) {
  volatile unsigned char *p = (volatile unsigned char *)d;
  while (n--) *p++ = (unsigned char)c;
  return d;
}
void *memcpy(void *d, const void *s, UINTN n) {
  volatile unsigned char *p = (volatile unsigned char *)d;
  const unsigned char *q = (const unsigned char *)s;
  while (n--) *p++ = *q++;
  return d;
}

/* ------------------------------------------------------------- hardware ops */

static uint32_t HwPciRead(void *ctx, uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint8_t width) {
  UINT32 v = 0xFFFFFFFF;
  EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL_WIDTH w =
      width == 1 ? EfiPciWidthUint8 : (width == 2 ? EfiPciWidthUint16 : EfiPciWidthUint32);
  (void)ctx;
  if (EFI_ERROR(gRb->Pci.Read(gRb, w, EFI_PCI_ADDRESS(bus, dev, fn, off), 1, &v))) return 0xFFFFFFFF;
  return width == 1 ? (v & 0xFF) : (width == 2 ? (v & 0xFFFF) : v);
}

static void HwPciWrite(void *ctx, uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint8_t width, uint32_t val) {
  UINT32 v = val;
  EFI_PCI_ROOT_BRIDGE_IO_PROTOCOL_WIDTH w =
      width == 1 ? EfiPciWidthUint8 : (width == 2 ? EfiPciWidthUint16 : EfiPciWidthUint32);
  (void)ctx;
  gRb->Pci.Write(gRb, w, EFI_PCI_ADDRESS(bus, dev, fn, off), 1, &v);
}

static uint64_t HwRdmsr(void *ctx, uint32_t msr) {
  uint32_t lo, hi;
  (void)ctx;
  __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
  return ((uint64_t)hi << 32) | lo;
}

static void HwLog(void *ctx, const char *t) {
  (void)ctx;
  while (*t && gLogLen < LOG_MAX - 1) gLog[gLogLen++] = *t++;
  gLog[gLogLen] = 0;
}

static const UD3_HW gHw = { 0, HwPciRead, HwPciWrite, HwRdmsr, HwLog };

/* ------------------------------------------------------------------ helpers */

static void FlushLog(void) {
  if (gRT == NULL || gLogLen == 0) return;
  gRT->SetVariable(L"Ud3P100Log", &gLogGuid,
                   EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                   gLogLen, gLog);
}

static void PrintLog(void) {
  CHAR16 buf[130];
  UINTN i = 0, n = 0;
  if (gST == NULL || gST->ConOut == NULL) return;
  while (i < gLogLen) {
    char c = gLog[i++];
    if (c == '\n') buf[n++] = L'\r';
    buf[n++] = (CHAR16)(unsigned char)c;
    if (n >= 126 || i == gLogLen) {
      buf[n] = 0;
      gST->ConOut->OutputString(gST->ConOut, buf);
      n = 0;
    }
  }
}

static BOOLEAN GuidEq(const EFI_GUID *a, const EFI_GUID *b) {
  const UINT8 *p = (const UINT8 *)a, *q = (const UINT8 *)b;
  UINTN i;
  for (i = 0; i < sizeof(EFI_GUID); i++)
    if (p[i] != q[i]) return FALSE;
  return TRUE;
}

static UD3_ENV gEnv;
static BOOLEAN gEnvOk;

/* End (exclusive) of the highest non-MMIO range the firmware memory map lists
 * below the driver's address ceiling. 0 if the map cannot be read.
 * Also records every map entry that reaches into 0x80000000..4 GB, of any
 * type, so the core never places a BAR on something the firmware reserved. */
static UINT64 MemoryMapTop(void) {
  UINTN size = 0, key, dsize, i;
  UINT32 dver;
  EFI_MEMORY_DESCRIPTOR *map = NULL, *d;
  UINT64 top = 0;
  EFI_STATUS s = gBS->GetMemoryMap(&size, NULL, &key, &dsize, &dver);
  gEnv.nexcl = 0;
  gEnvOk = FALSE;
  if (s != EFI_BUFFER_TOO_SMALL || size == 0) return 0;
  size += 8 * dsize;
  if (EFI_ERROR(gBS->AllocatePool(EfiBootServicesData, size, (VOID **)&map))) return 0;
  s = gBS->GetMemoryMap(&size, map, &key, &dsize, &dver);
  if (!EFI_ERROR(s)) {
    gEnvOk = TRUE;
    for (i = 0; i + dsize <= size; i += dsize) {
      UINT64 end;
      d = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)map + i);
      end = d->PhysicalStart + (d->NumberOfPages << 12);
      if (d->NumberOfPages && d->PhysicalStart < 0x100000000ULL && end > 0x80000000ULL) {
        if (gEnv.nexcl < UD3_MAX_EXCL) {
          gEnv.excl[gEnv.nexcl].lo = d->PhysicalStart;
          gEnv.excl[gEnv.nexcl].hi = end - 1;
          gEnv.nexcl++;
        } else {
          gEnvOk = FALSE;        /* too many to track: do not place small BARs at all */
        }
      }
      if (d->Type == EfiMemoryMappedIO || d->Type == EfiMemoryMappedIOPortSpace) continue;
      if (d->PhysicalStart > UD3_CEILING) continue;
      if (end > top) top = end;
    }
  }
  gBS->FreePool(map);
  return top;
}

/* --------------------------------------------------------------------- ACPI */

static UINT32 Rd32(const UINT8 *p) { return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24); }
static UINT64 Rd64(const UINT8 *p) { return (UINT64)Rd32(p) | ((UINT64)Rd32(p + 4) << 32); }

static UINT8 *gDsdt1, *gDsdt2;

static void FindDsdt(void) {
  UINT8 *rsdp = NULL, *fadt = NULL;
  UINTN i;
  gDsdt1 = gDsdt2 = NULL;
  for (i = 0; i < gST->NumberOfTableEntries; i++) {
    EFI_CONFIGURATION_TABLE *t = &gST->ConfigurationTable[i];
    if (GuidEq(&t->VendorGuid, &gAcpi20Guid)) { rsdp = (UINT8 *)t->VendorTable; break; }
    if (GuidEq(&t->VendorGuid, &gAcpi10Guid)) rsdp = (UINT8 *)t->VendorTable;
  }
  if (rsdp == NULL) { ud3_log(&gHw, "dsdt: no ACPI tables installed yet\n"); return; }

  if (rsdp[15] >= 2 && Rd64(rsdp + 24) != 0) {
    UINT8 *xsdt = (UINT8 *)(UINTN)Rd64(rsdp + 24);
    UINT32 n = (Rd32(xsdt + 4) - 36) / 8;
    for (i = 0; i < n; i++) {
      UINT8 *h = (UINT8 *)(UINTN)Rd64(xsdt + 36 + 8 * i);
      if (h && h[0] == 'F' && h[1] == 'A' && h[2] == 'C' && h[3] == 'P') { fadt = h; break; }
    }
  }
  if (fadt == NULL && Rd32(rsdp + 16) != 0) {
    UINT8 *rsdt = (UINT8 *)(UINTN)Rd32(rsdp + 16);
    UINT32 n = (Rd32(rsdt + 4) - 36) / 4;
    for (i = 0; i < n; i++) {
      UINT8 *h = (UINT8 *)(UINTN)Rd32(rsdt + 36 + 4 * i);
      if (h && h[0] == 'F' && h[1] == 'A' && h[2] == 'C' && h[3] == 'P') { fadt = h; break; }
    }
  }
  if (fadt == NULL) { ud3_log(&gHw, "dsdt: FADT not found\n"); return; }

  gDsdt1 = (UINT8 *)(UINTN)Rd32(fadt + 40);
  if (Rd32(fadt + 4) >= 148) gDsdt2 = (UINT8 *)(UINTN)Rd64(fadt + 140);
  if (gDsdt2 == gDsdt1) gDsdt2 = NULL;
  if (gDsdt1 == NULL) { gDsdt1 = gDsdt2; gDsdt2 = NULL; }
}

/* Value of a 32-bit Name(xxxx, 0x........) in the DSDT; FALSE if absent. */
static BOOLEAN DsdtName32(const UINT8 *t, const char *name, UINT32 *value) {
  UINT32 len, i;
  if (t == NULL) return FALSE;
  len = Rd32(t + 4);
  for (i = 36; i + 10 <= len; i++) {
    if (t[i] == 0x08 && t[i + 1] == (UINT8)name[0] && t[i + 2] == (UINT8)name[1] &&
        t[i + 3] == (UINT8)name[2] && t[i + 4] == (UINT8)name[3] && t[i + 5] == 0x0C) {
      *value = Rd32(t + i + 6);
      return TRUE;
    }
  }
  return FALSE;
}

/* The host bridge's 32-bit memory window, as the firmware filled it into the
 * DSDT (MBB_ = base, MBL_ = length on AMI Aptio IV). Unknown stays 0,0. */
static void ReadRoot32(void) {
  UINT32 base = 0, len = 0;
  gEnv.root32_lo = gEnv.root32_hi = 0;
  if (DsdtName32(gDsdt1, "MBB_", &base) && DsdtName32(gDsdt1, "MBL_", &len) &&
      base >= 0x80000000u && len != 0 && (UINT64)base + len <= 0x100000000ULL) {
    gEnv.root32_lo = base;
    gEnv.root32_hi = (UINT64)base + len - 1;
  }
  ud3_log_kv(&gHw, "acpi 32-bit window ", gEnv.root32_lo, 8);
  ud3_log_kv(&gHw, "..", gEnv.root32_hi, 8);
  ud3_log_kv(&gHw, " memmap entries below 4G=", (UINT64)gEnv.nexcl, 2);
  ud3_log(&gHw, gEnvOk ? "\n" : " (unusable)\n");
}

static void PatchOneDsdt(UINT8 *dsdt) {
  if (dsdt == NULL) return;
  ud3_log_kv(&gHw, "dsdt at ", (UINT64)(UINTN)dsdt, 10);
  ud3_log(&gHw, "\n");
  ud3_patch_dsdt(&gHw, dsdt, Rd32(dsdt + 4), gState.lo, gState.hi);
}

static void PatchDsdt(void) {
  PatchOneDsdt(gDsdt1);
  PatchOneDsdt(gDsdt2);
}

/* --------------------------------------------------------------------- work */

static void RunSetup(void) {
  int rc;
  UINT64 top;

  if (gAttempted) return;
  if (gRb == NULL && EFI_ERROR(gBS->LocateProtocol(&gRbIoGuid, NULL, (VOID **)&gRb))) {
    gRb = NULL;
    return;                      /* PCI root bridge not up yet; a later event retries */
  }
  gAttempted = TRUE;

  top = MemoryMapTop();
  FindDsdt();
  ReadRoot32();
  rc = ud3_plan(&gHw, &gState, top, gEnvOk ? &gEnv : NULL);
  if (rc == UD3_OK) {
#ifdef UD3_DRYRUN
    ud3_log(&gHw, "DRY RUN: plan only, nothing was written\n");
#else
    rc = ud3_apply(&gHw, &gState);
    if (rc == UD3_OK) PatchDsdt();
#endif
  }
  ud3_log_kv(&gHw, "result=", (UINT64)(UINT32)rc, 8);
  ud3_log(&gHw, "\n");
  FlushLog();
}

static VOID EFIAPI OnBoot(IN EFI_EVENT Event, IN VOID *Context) {
  (void)Event; (void)Context;
  if (!gAttempted) {
    ud3_log(&gHw, "[boot event]\n");
    RunSetup();
  } else if (gState.applied) {
    ud3_refresh(&gHw, &gState);
  }
}

static VOID EFIAPI OnExitBootServices(IN EFI_EVENT Event, IN VOID *Context) {
  UINTN before = gLogLen;
  (void)Event; (void)Context;
  if (gState.applied && gRb != NULL) {
    int rc = ud3_refresh(&gHw, &gState);
    /* Only touch NVRAM here if there is something new to report. */
    if (rc != UD3_OK || gLogLen != before) {
      ud3_log(&gHw, "[exit boot services refresh]\n");
      FlushLog();
    }
  }
}

EFI_STATUS EFIAPI EfiMain(IN EFI_HANDLE ImageHandle, IN EFI_SYSTEM_TABLE *SystemTable) {
  EFI_EVENT ev;
  EFI_HANDLE *handles = NULL;
  UINTN count = 0;
  (void)ImageHandle;

  gST = SystemTable;
  gBS = SystemTable->BootServices;
  gRT = SystemTable->RuntimeServices;

#ifdef UD3_DRYRUN
  ud3_log(&gHw, UD3_VERSION " (dry run)\n");
#else
  ud3_log(&gHw, UD3_VERSION "\n");
#endif

  gBS->CreateEventEx(EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnBoot, NULL, &gReadyToBootGuid, &ev);
  gBS->CreateEventEx(EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnBoot, NULL, &gLegacyBootGuid, &ev);
  gBS->CreateEvent(EVT_SIGNAL_EXIT_BOOT_SERVICES, TPL_CALLBACK, OnExitBootServices, NULL, &ev);

  /* If PCI is already enumerated we were loaded late (from disk): act now. */
  if (!EFI_ERROR(gBS->LocateHandleBuffer(ByProtocol, &gPciIoGuid, NULL, &count, &handles)) && count > 0) {
    gBS->FreePool(handles);
    ud3_log(&gHw, "[loaded after PCI enumeration]\n");
    RunSetup();
    PrintLog();
  }
  return EFI_SUCCESS;
}
