/*
 * ud3core.h : hardware-independent core of Ud3P100Dxe.
 *
 * Places large 64-bit prefetchable BARs (e.g. Tesla P100, 16 GB) above 4 GB on
 * AMD 990FX + FX (Family 15h) boards whose firmware cannot do it, and opens the
 * chipset path that routes that address range.
 *
 * Chipset register knowledge (CPU northbridge MMIO window, host bridge gate at
 * 00:00.0 reg 0x94, root port 64-bit prefetchable quirk) comes from
 * 990fxOrchestrator v9.5 by XscannedX (MIT). This file is a new implementation.
 *
 * All hardware access goes through UD3_HW so the logic can be unit tested on a
 * simulated machine.
 */
#ifndef UD3CORE_H
#define UD3CORE_H

#include <stdint.h>

typedef struct UD3_HW {
  void *ctx;
  /* width is 1, 2 or 4 bytes; off is 0..0xFF */
  uint32_t (*pci_read)(void *ctx, uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint8_t width);
  void (*pci_write)(void *ctx, uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint8_t width, uint32_t val);
  uint64_t (*rdmsr)(void *ctx, uint32_t msr);
  void (*log)(void *ctx, const char *text);
} UD3_HW;

#define UD3_MAX_BARS 3   /* 64-bit BARs per function: at most 3 */
#define UD3_MAX_DEVS 4

typedef struct {
  uint8_t off;        /* config offset of the low dword */
  uint64_t size;
  uint64_t old_addr;  /* address before this driver touched it */
  uint64_t addr;      /* address assigned by this driver */
} UD3_BAR;

typedef struct {
  uint8_t br_dev, br_fn;  /* root port on bus 0 */
  uint8_t sec_bus;        /* device is at sec_bus:00.0 */
  uint16_t br_vid, br_did, dev_vid, dev_did;
  uint8_t nbars;
  UD3_BAR bars[UD3_MAX_BARS];
  uint64_t win_lo, win_hi;                 /* new prefetchable window, inclusive */
  uint16_t old_pbase, old_plimit;          /* bridge regs 0x24 / 0x26 before */
  uint32_t old_ubase, old_ulimit;          /* bridge regs 0x28 / 0x2C before */
  uint8_t applied;

  /* The device's unplaced 32-bit memory BAR and I/O BAR (one of each at most),
   * and the root port windows that carry them. size 0 = none / not handled. */
  uint8_t m32_off, io_off;
  uint32_t m32_size, m32_addr;
  uint32_t io_size, io_addr;
  uint16_t old_mbase, old_mlimit;          /* bridge regs 0x20 / 0x22 before */
  uint8_t old_iobase, old_iolimit;         /* bridge regs 0x1C / 0x1D before */
  uint16_t old_ioub, old_iolu;             /* bridge regs 0x30 / 0x32 before */
  uint16_t old_cmd;                        /* device command register before */
  uint8_t small_applied;
} UD3_DEV;

typedef struct { uint64_t lo, hi; } UD3_RANGE;   /* inclusive */

/* Facts the firmware glue knows and the core cannot read from hardware. */
#define UD3_MAX_EXCL 48
typedef struct {
  uint64_t root32_lo, root32_hi;   /* host bridge 32-bit memory window from ACPI; 0,0 = unknown */
  int nexcl;
  UD3_RANGE excl[UD3_MAX_EXCL];    /* firmware memory map entries below 4 GB: never allocate there */
} UD3_ENV;

typedef struct {
  uint8_t planned;   /* ud3_plan succeeded */
  uint8_t applied;   /* ud3_apply succeeded */
  uint8_t ndevs;
  UD3_DEV devs[UD3_MAX_DEVS];
  uint64_t lo, hi;   /* overall 64-bit range, inclusive, 16 MB aligned */
  uint8_t nb_needed; /* 1 if a northbridge window must be written */
  uint8_t nb_slot;
  uint32_t nb_base_reg, nb_limit_reg;
  uint32_t gate_old;
} UD3_STATE;

/* Return codes */
#define UD3_OK            0
#define UD3_NOTHING       1   /* supported chipset, but no device needs help */
#define UD3_E_CHIPSET    -1   /* not an AMD 990FX-class + Family 15h platform */
#define UD3_E_NOSPACE    -2   /* no room below the address ceiling */
#define UD3_E_NBWINDOW   -3   /* cannot find a usable northbridge window */
#define UD3_E_BRIDGE     -4   /* a root port did not accept a 64-bit window */
#define UD3_E_VERIFY     -5   /* a register did not read back as written */

/* Highest address this driver will ever assign (256 GB - 1, the ceiling
 * 990fxOrchestrator uses on the same chipset family). */
#define UD3_CEILING 0x3FFFFFFFFFULL

/*
 * ud3_plan: read-only. Finds devices and computes the layout.
 * memmap_top is the end (exclusive) of the highest RAM/reserved range the
 * firmware memory map reports below the ceiling; the core also reads TOM2.
 * env may be NULL; then the 32-bit memory BAR and I/O BAR are left to the OS.
 */
int ud3_plan(const UD3_HW *hw, UD3_STATE *st, uint64_t memmap_top, const UD3_ENV *env);

/* ud3_apply: writes BARs, bridge windows, northbridge window and gate.
 * Rolls back the device/bridge writes of a device whose bridge refuses. */
int ud3_apply(const UD3_HW *hw, UD3_STATE *st);

/* ud3_refresh: after a successful apply, re-checks every register and
 * rewrites any that firmware changed afterwards. Safe to call repeatedly. */
int ud3_refresh(const UD3_HW *hw, UD3_STATE *st);

/*
 * ud3_patch_dsdt: store the 64-bit window [lo, hi] into the six host bridge
 * variables of an AMI Aptio IV DSDT (MABL MABH MALL MALH MAML MAMH) and fix the
 * table checksum. Returns UD3_OK, or UD3_E_VERIFY if the table does not carry
 * exactly one 32-bit declaration of each name (nothing is changed then).
 */
int ud3_patch_dsdt(const UD3_HW *hw, uint8_t *dsdt, uint32_t len, uint64_t lo, uint64_t hi);

/* Logging helpers shared with the UEFI glue. */
void ud3_log(const UD3_HW *hw, const char *s);
void ud3_log_hex(const UD3_HW *hw, uint64_t v, int digits);
void ud3_log_kv(const UD3_HW *hw, const char *key, uint64_t v, int digits);

#endif
