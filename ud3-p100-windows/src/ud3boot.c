/*
 * Ud3Boot: tiny boot loader for the internal EFI partition.
 *   1. Loads \EFI\ud3\Ud3P100Dxe.efi from the partition it was started from
 *      (no controller reconnect, same as "load -nc" in the shell).
 *   2. Starts \EFI\Microsoft\Boot\bootmgfw.efi from the same partition.
 * A missing or failing driver never blocks Windows: the error is shown for a
 * few seconds and the boot continues. If Windows itself cannot be started the
 * loader returns the error, so the firmware moves on to its next boot entry.
 */
#include <Uefi.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/DevicePath.h>

#define UD3BOOT_VERSION L"Ud3Boot 0.1"
#define DRIVER_PATH  L"\\EFI\\ud3\\Ud3P100Dxe.efi"
#define WINDOWS_PATH L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi"

static EFI_GUID gLoadedImageGuid = { 0x5B1B31A1, 0x9562, 0x11d2, { 0x8E, 0x3F, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B } };
static EFI_GUID gDevicePathGuid  = { 0x09576e91, 0x6d3f, 0x11d2, { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };

static EFI_SYSTEM_TABLE  *gST;
static EFI_BOOT_SERVICES *gBS;

static void Print(const CHAR16 *s) {
  if (gST->ConOut != NULL) gST->ConOut->OutputString(gST->ConOut, (CHAR16 *)s);
}

static void PrintStatus(const CHAR16 *what, const CHAR16 *file, EFI_STATUS st) {
  static const CHAR16 hex[] = L"0123456789abcdef";
  CHAR16 buf[20];
  int i;
  buf[0] = L'0'; buf[1] = L'x';
  for (i = 0; i < 16; i++) buf[2 + i] = hex[(st >> (60 - 4 * i)) & 0xF];
  buf[18] = 0;
  Print(L"Ud3Boot: "); Print(what); Print(L" "); Print(file);
  Print(L" status="); Print(buf); Print(L"\r\n");
}

static UINTN StrBytes(const CHAR16 *s) {  /* size in bytes including the terminator */
  UINTN n = 0;
  while (s[n] != 0) n++;
  return (n + 1) * sizeof(CHAR16);
}

static UINTN NodeLen(const EFI_DEVICE_PATH_PROTOCOL *n) {
  return (UINTN)n->Length[0] | ((UINTN)n->Length[1] << 8);
}

/* Device path of "file" on the device "dev". Caller frees. NULL on any problem. */
static EFI_DEVICE_PATH_PROTOCOL *MakeFilePath(EFI_HANDLE dev, const CHAR16 *file) {
  EFI_DEVICE_PATH_PROTOCOL *base = NULL, *n;
  UINT8 *out = NULL, *p;
  UINTN baseLen = 0, strLen = StrBytes(file), nodeLen = 4 + strLen, i, guard = 0;

  if (dev == NULL) return NULL;
  if (EFI_ERROR(gBS->HandleProtocol(dev, &gDevicePathGuid, (VOID **)&base)) || base == NULL) return NULL;
  for (n = base; !(n->Type == 0x7F && n->SubType == 0xFF); n = (EFI_DEVICE_PATH_PROTOCOL *)((UINT8 *)n + NodeLen(n))) {
    if (NodeLen(n) < 4 || ++guard > 64) return NULL;   /* malformed path: refuse rather than walk off */
    baseLen += NodeLen(n);
  }
  if (nodeLen > 0xFFFF) return NULL;
  if (EFI_ERROR(gBS->AllocatePool(EfiBootServicesData, baseLen + nodeLen + 4, (VOID **)&out)) || out == NULL) return NULL;
  p = out;
  for (i = 0; i < baseLen; i++) *p++ = ((UINT8 *)base)[i];
  *p++ = 0x04; *p++ = 0x04;                              /* media device path, file path node */
  *p++ = (UINT8)(nodeLen & 0xFF); *p++ = (UINT8)(nodeLen >> 8);
  for (i = 0; i < strLen; i++) *p++ = ((const UINT8 *)file)[i];
  *p++ = 0x7F; *p++ = 0xFF; *p++ = 4; *p++ = 0;          /* end of path */
  return (EFI_DEVICE_PATH_PROTOCOL *)out;
}

static EFI_STATUS LoadAndStart(EFI_HANDLE parent, EFI_HANDLE dev, const CHAR16 *file) {
  EFI_DEVICE_PATH_PROTOCOL *dp = MakeFilePath(dev, file);
  EFI_HANDLE img = NULL;
  EFI_STATUS st;

  if (dp == NULL) { PrintStatus(L"cannot build path for", file, EFI_OUT_OF_RESOURCES); return EFI_OUT_OF_RESOURCES; }
  st = gBS->LoadImage(FALSE, parent, dp, NULL, 0, &img);
  gBS->FreePool(dp);
  if (EFI_ERROR(st)) { PrintStatus(L"cannot load", file, st); return st; }
  st = gBS->StartImage(img, NULL, NULL);
  if (EFI_ERROR(st)) PrintStatus(L"returned from", file, st);
  return st;
}

EFI_STATUS EFIAPI EfiMain(IN EFI_HANDLE ImageHandle, IN EFI_SYSTEM_TABLE *SystemTable) {
  EFI_LOADED_IMAGE_PROTOCOL *li = NULL;
  EFI_STATUS st;

  gST = SystemTable;
  gBS = SystemTable->BootServices;
  Print(UD3BOOT_VERSION L"\r\n");

  st = gBS->HandleProtocol(ImageHandle, &gLoadedImageGuid, (VOID **)&li);
  if (EFI_ERROR(st) || li == NULL || li->DeviceHandle == NULL) {
    PrintStatus(L"cannot find own device", L"", st);
    gBS->Stall(3000000);
    return EFI_ERROR(st) ? st : EFI_NOT_FOUND;
  }

  st = LoadAndStart(ImageHandle, li->DeviceHandle, DRIVER_PATH);
  if (EFI_ERROR(st)) {
    Print(L"Ud3Boot: P100 setup was NOT applied. Starting Windows anyway in 5 seconds.\r\n");
    gBS->Stall(5000000);
  }

  st = LoadAndStart(ImageHandle, li->DeviceHandle, WINDOWS_PATH);
  /* Only reached if Windows could not be started or gave control back. */
  Print(L"Ud3Boot: Windows did not start from this partition.\r\n");
  gBS->Stall(5000000);
  return EFI_ERROR(st) ? st : EFI_LOAD_ERROR;
}
