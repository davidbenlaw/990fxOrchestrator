/*
 * ud3core.c : see ud3core.h.
 * No libc, no UEFI dependencies. Everything here is exercised by test_host.c.
 */
#include "ud3core.h"

#define VID_ATI     0x1002
#define VID_AMD     0x1022
#define DID_F15_F1  0x1601   /* Family 15h models 00h-0Fh, D18F1 (address map) */

#define NB_DEV      0x18
#define NB_FN       1
#define NB_WINDOWS  8
#define GATE_REG    0x94

#define MSR_SYSCFG  0xC0010010u
#define MSR_TOM2    0xC001001Du

#define SZ_1M   0x100000ULL
#define SZ_16M  0x1000000ULL
#define SZ_4G   0x100000000ULL

/* ------------------------------------------------------------------ logging */

void ud3_log(const UD3_HW *hw, const char *s) {
  if (hw->log) hw->log(hw->ctx, s);
}

void ud3_log_hex(const UD3_HW *hw, uint64_t v, int digits) {
  char b[19];
  int i;
  if (digits < 1) digits = 1;
  if (digits > 16) digits = 16;
  b[0] = '0'; b[1] = 'x';
  for (i = 0; i < digits; i++) {
    unsigned n = (unsigned)((v >> (4 * (digits - 1 - i))) & 0xF);
    b[2 + i] = (char)(n < 10 ? '0' + n : 'a' + n - 10);
  }
  b[2 + digits] = 0;
  ud3_log(hw, b);
}

void ud3_log_kv(const UD3_HW *hw, const char *key, uint64_t v, int digits) {
  ud3_log(hw, key);
  ud3_log_hex(hw, v, digits);
}

static void log_bdf(const UD3_HW *hw, uint8_t bus, uint8_t dev, uint8_t fn) {
  char b[8];
  static const char h[] = "0123456789abcdef";
  b[0] = h[bus >> 4]; b[1] = h[bus & 15]; b[2] = ':';
  b[3] = h[dev >> 4]; b[4] = h[dev & 15]; b[5] = '.';
  b[6] = h[fn & 7]; b[7] = 0;
  ud3_log(hw, b);
}

/* --------------------------------------------------------------- pci helpers */

static uint32_t rd(const UD3_HW *hw, uint8_t b, uint8_t d, uint8_t f, uint8_t off, uint8_t w) {
  return hw->pci_read(hw->ctx, b, d, f, off, w);
}
static void wr(const UD3_HW *hw, uint8_t b, uint8_t d, uint8_t f, uint8_t off, uint8_t w, uint32_t v) {
  hw->pci_write(hw->ctx, b, d, f, off, w, v);
}

static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }
static uint64_t align_down(uint64_t v, uint64_t a) { return v & ~(a - 1); }

static int present(const UD3_HW *hw, uint8_t b, uint8_t d, uint8_t f) {
  uint32_t id = rd(hw, b, d, f, 0x00, 4);
  return (id & 0xFFFF) != 0xFFFF && (id & 0xFFFF) != 0x0000;
}

static uint8_t fn_count(const UD3_HW *hw, uint8_t b, uint8_t d) {
  return (rd(hw, b, d, 0, 0x0E, 1) & 0x80) ? 8 : 1;
}

/* Size a 64-bit memory BAR with decoding switched off. Returns 0 if absent. */
static uint64_t size_bar64(const UD3_HW *hw, uint8_t b, uint8_t d, uint8_t f, uint8_t off) {
  uint32_t lo = rd(hw, b, d, f, off, 4);
  uint32_t hi = rd(hw, b, d, f, (uint8_t)(off + 4), 4);
  uint32_t mlo, mhi;
  uint64_t mask;
  wr(hw, b, d, f, off, 4, 0xFFFFFFFF);
  wr(hw, b, d, f, (uint8_t)(off + 4), 4, 0xFFFFFFFF);
  mlo = rd(hw, b, d, f, off, 4);
  mhi = rd(hw, b, d, f, (uint8_t)(off + 4), 4);
  wr(hw, b, d, f, off, 4, lo);
  wr(hw, b, d, f, (uint8_t)(off + 4), 4, hi);
  mask = (((uint64_t)mhi) << 32) | (mlo & 0xFFFFFFF0u);
  if (mask == 0) return 0;
  return (~mask) + 1;   /* lowest set bit of the mask == size */
}

/* ------------------------------------------------------------- chipset check */

static int chipset_ok(const UD3_HW *hw) {
#ifdef UD3_QEMU_TEST   /* emulator test build only: accept any platform */
  ud3_log(hw, "QEMU TEST BUILD: chipset checks and chipset writes are disabled\n");
  return 1;
#else
  uint32_t host = rd(hw, 0, 0, 0, 0x00, 4);
  uint32_t nb = rd(hw, 0, NB_DEV, NB_FN, 0x00, 4);
  ud3_log_kv(hw, "host bridge 00:00.0 id=", host, 8);
  ud3_log_kv(hw, "  cpu nb 00:18.1 id=", nb, 8);
  ud3_log(hw, "\n");
  if ((host & 0xFFFF) != VID_ATI) return 0;
  if ((nb & 0xFFFF) != VID_AMD || (nb >> 16) != DID_F15_F1) return 0;
  return 1;
#endif
}

/* ------------------------------------------------------------------ planning */

static void small_scan(const UD3_HW *hw, UD3_DEV *dv);
static void small_plan(const UD3_HW *hw, UD3_STATE *st, const UD3_ENV *env);


/*
 * Inspect the device behind one root port. Returns 1 and fills *dv if function
 * 0 has a 64-bit prefetchable BAR of 4 GB or more that firmware could not
 * place, and nothing else behind the port would be disturbed by moving the
 * port's prefetchable window.
 */
static int inspect_port(const UD3_HW *hw, uint8_t bd, uint8_t bf, UD3_DEV *dv) {
  uint8_t sec = (uint8_t)rd(hw, 0, bd, bf, 0x19, 1);
  uint8_t sub = (uint8_t)rd(hw, 0, bd, bf, 0x1A, 1);
  uint32_t id;
  uint16_t cmd;
  uint8_t off, nf, f;
  int big = 0;

  if (sec == 0 || sub != sec) return 0;         /* not enumerated, or a switch below */
  if (!present(hw, sec, 0, 0)) return 0;
  if ((rd(hw, sec, 0, 0, 0x0E, 1) & 0x7F) != 0) return 0;  /* not a plain endpoint */

  id = rd(hw, sec, 0, 0, 0x00, 4);
  dv->br_dev = bd; dv->br_fn = bf; dv->sec_bus = sec;
  dv->dev_vid = (uint16_t)(id & 0xFFFF); dv->dev_did = (uint16_t)(id >> 16);
  id = rd(hw, 0, bd, bf, 0x00, 4);
  dv->br_vid = (uint16_t)(id & 0xFFFF); dv->br_did = (uint16_t)(id >> 16);
  dv->nbars = 0; dv->applied = 0;

  /*
   * Read-only pass first. A device whose 64-bit prefetchable BARs all hold an
   * address is one the firmware placed: leave it completely alone (no sizing
   * probes, no decode toggling). This keeps the display adapter and every
   * other healthy device untouched.
   */
  {
    int unplaced = 0;
    for (off = 0x10; off <= 0x20; off += 4) {
      uint32_t lo = rd(hw, sec, 0, 0, off, 4);
      if (lo & 1) continue;
      if ((lo & 0x6) != 0x4) continue;
      if ((lo & 0x8) && (lo & 0xFFFFFFF0u) == 0 && rd(hw, sec, 0, 0, (uint8_t)(off + 4), 4) == 0) unplaced = 1;
      off += 4;
    }
    if (!unplaced) return 0;
  }

  /* Size the BARs of function 0 with memory and I/O decoding off. */
  cmd = (uint16_t)rd(hw, sec, 0, 0, 0x04, 2);
  wr(hw, sec, 0, 0, 0x04, 2, (uint32_t)(cmd & ~0x3u));
  for (off = 0x10; off <= 0x24; off += 4) {
    uint32_t lo = rd(hw, sec, 0, 0, off, 4);
    int is64, pref;
    if (lo & 1) continue;                       /* I/O BAR */
    is64 = ((lo & 0x6) == 0x4);
    pref = ((lo & 0x8) != 0);
    if (!is64) {
      if (pref && (lo & 0xFFFFFFF0u) != 0) {    /* placed 32-bit prefetchable BAR */
        wr(hw, sec, 0, 0, 0x04, 2, cmd);
        ud3_log(hw, "  skip: has an assigned 32-bit prefetchable BAR\n");
        return 0;
      }
      continue;
    }
    if (off > 0x20) break;                      /* no room for an upper dword */
    if (pref) {
      uint32_t hi = rd(hw, sec, 0, 0, (uint8_t)(off + 4), 4);
      uint64_t addr = (((uint64_t)hi) << 32) | (lo & 0xFFFFFFF0u);
      uint64_t size;
      if (addr != 0) {                          /* a placed prefetchable BAR next to an unplaced one */
        wr(hw, sec, 0, 0, 0x04, 2, cmd);
        ud3_log(hw, "  skip: mixes placed and unplaced prefetchable BARs\n");
        return 0;
      }
      size = size_bar64(hw, sec, 0, 0, off);
      if (size != 0) {
        if (dv->nbars >= UD3_MAX_BARS) { wr(hw, sec, 0, 0, 0x04, 2, cmd); return 0; }
        dv->bars[dv->nbars].off = off;
        dv->bars[dv->nbars].size = size;
        dv->bars[dv->nbars].old_addr = 0;
        dv->bars[dv->nbars].addr = 0;
        dv->nbars++;
        if (size >= SZ_4G) big = 1;             /* firmware cannot place 4 GB or more */
      }
    }
    off += 4;                                   /* skip the upper dword */
  }
  wr(hw, sec, 0, 0, 0x04, 2, cmd);
  if (!big) return 0;

  /* Other functions must not own a placed prefetchable BAR. */
  nf = fn_count(hw, sec, 0);
  for (f = 1; f < nf; f++) {
    if (!present(hw, sec, 0, f)) continue;
    for (off = 0x10; off <= 0x24; off += 4) {
      uint32_t lo = rd(hw, sec, 0, f, off, 4);
      if (lo & 1) continue;
      if ((lo & 0x6) == 0x4) {
        uint32_t hi = rd(hw, sec, 0, f, (uint8_t)(off + 4), 4);
        if ((lo & 0x8) && ((lo & 0xFFFFFFF0u) || hi)) {
          ud3_log(hw, "  skip: another function has an assigned prefetchable BAR\n");
          return 0;
        }
        off += 4;
      } else if ((lo & 0x8) && (lo & 0xFFFFFFF0u)) {
        ud3_log(hw, "  skip: another function has an assigned prefetchable BAR\n");
        return 0;
      }
    }
  }

  dv->old_pbase = (uint16_t)rd(hw, 0, bd, bf, 0x24, 2);
  dv->old_plimit = (uint16_t)rd(hw, 0, bd, bf, 0x26, 2);
  dv->old_ubase = rd(hw, 0, bd, bf, 0x28, 4);
  dv->old_ulimit = rd(hw, 0, bd, bf, 0x2C, 4);
  return 1;
}

static void sort_bars_desc(UD3_DEV *dv) {
  int i, j;
  for (i = 0; i < dv->nbars; i++)
    for (j = i + 1; j < dv->nbars; j++)
      if (dv->bars[j].size > dv->bars[i].size) {
        UD3_BAR t = dv->bars[i]; dv->bars[i] = dv->bars[j]; dv->bars[j] = t;
      }
}

static void decode_window(const UD3_HW *hw, int n, uint32_t *breg, uint32_t *lreg,
                          uint64_t *base, uint64_t *limit) {
  *breg = rd(hw, 0, NB_DEV, NB_FN, (uint8_t)(0x80 + 8 * n), 4);
  *lreg = rd(hw, 0, NB_DEV, NB_FN, (uint8_t)(0x84 + 8 * n), 4);
  *base = ((uint64_t)(*breg >> 8)) << 16;
  *limit = (((uint64_t)(*lreg >> 8)) << 16) | 0xFFFF;
}

static int plan_nb_window(const UD3_HW *hw, UD3_STATE *st, uint32_t route_addr) {
  int n, slot = -1, tmpl = -1, any = -1;
  uint32_t breg, lreg, dst = 0;
  uint64_t base, limit;

  st->nb_needed = 1;
  for (n = 0; n < NB_WINDOWS; n++) {
    decode_window(hw, n, &breg, &lreg, &base, &limit);
    ud3_log_kv(hw, "  nb window ", (uint64_t)n, 1);
    ud3_log_kv(hw, " base=", breg, 8);
    ud3_log_kv(hw, " limit=", lreg, 8);
    ud3_log(hw, (breg & 3) ? " on\n" : " off\n");
    if (!(breg & 3)) {
      if (slot < 0 || n == 1) slot = (slot == 1) ? 1 : n;   /* prefer slot 1 */
      continue;
    }
    if (any < 0) any = n;
    if (tmpl < 0 && route_addr && base <= route_addr && route_addr <= limit) tmpl = n;
    if (base <= st->lo && limit >= st->hi) {
      st->nb_needed = 0;                         /* already routed */
    } else if (limit >= st->lo && base <= st->hi) {
      ud3_log(hw, "  error: an enabled nb window partly overlaps the planned range\n");
      return UD3_E_NBWINDOW;
    }
  }
  if (!st->nb_needed) { ud3_log(hw, "  range already routed by the northbridge\n"); return UD3_OK; }
  if (tmpl < 0) tmpl = any;
  if (tmpl < 0 || slot < 0) {
    ud3_log(hw, "  error: no template window or no free window\n");
    return UD3_E_NBWINDOW;
  }
  decode_window(hw, tmpl, &breg, &lreg, &base, &limit);
  dst = lreg & 0x77;                              /* DstNode [2:0], DstLink [5:4] */
  st->nb_slot = (uint8_t)slot;
  st->nb_base_reg = (uint32_t)(((st->lo >> 16) & 0xFFFFFF) << 8) | 0x3;
  st->nb_limit_reg = (uint32_t)(((st->hi >> 16) & 0xFFFFFF) << 8) | dst;
  ud3_log_kv(hw, "  plan nb slot ", (uint64_t)slot, 1);
  ud3_log_kv(hw, " (dst from window ", (uint64_t)tmpl, 1);
  ud3_log_kv(hw, ") base=", st->nb_base_reg, 8);
  ud3_log_kv(hw, " limit=", st->nb_limit_reg, 8);
  ud3_log(hw, "\n");
  return UD3_OK;
}

int ud3_plan(const UD3_HW *hw, UD3_STATE *st, uint64_t memmap_top, const UD3_ENV *env) {
  uint8_t d, f, nf;
  uint64_t top = memmap_top, cursor, syscfg, tom2;
  uint32_t route_addr = 0;
  int i, k, rc;

  st->planned = 0; st->applied = 0; st->ndevs = 0;

  if (!chipset_ok(hw)) {
    ud3_log(hw, "not an AMD 990FX-class chipset with an FX Family 15h CPU: nothing done\n");
    return UD3_E_CHIPSET;
  }

  /* Top of RAM: firmware memory map, raised to TOM2 if that is higher. */
#ifdef UD3_QEMU_TEST
  syscfg = 0; tom2 = 0;
#else
  syscfg = hw->rdmsr(hw->ctx, MSR_SYSCFG);
  tom2 = hw->rdmsr(hw->ctx, MSR_TOM2);
#endif
  ud3_log_kv(hw, "memmap top=", memmap_top, 10);
  ud3_log_kv(hw, " syscfg=", syscfg, 8);
  ud3_log_kv(hw, " tom2=", tom2, 10);
  ud3_log(hw, "\n");
  if ((syscfg & (1u << 21)) && tom2 > top) top = tom2;
  if (top < SZ_4G) top = SZ_4G;

  /* Find devices. */
  for (d = 0; d < 32; d++) {
    if (!present(hw, 0, d, 0)) continue;
    nf = fn_count(hw, 0, d);
    for (f = 0; f < nf; f++) {
      UD3_DEV dv;
      if (!present(hw, 0, d, f)) continue;
      if ((rd(hw, 0, d, f, 0x0E, 1) & 0x7F) != 1) continue;   /* PCI-PCI bridge only */
      if (!inspect_port(hw, d, f, &dv)) continue;
      ud3_log(hw, "candidate "); log_bdf(hw, dv.sec_bus, 0, 0);
      ud3_log_kv(hw, " id=", ((uint32_t)dv.dev_did << 16) | dv.dev_vid, 8);
      ud3_log_kv(hw, " subsys=", rd(hw, dv.sec_bus, 0, 0, 0x2C, 4), 8);
      ud3_log(hw, " behind "); log_bdf(hw, 0, d, f);
      ud3_log_kv(hw, " id=", ((uint32_t)dv.br_did << 16) | dv.br_vid, 8);
      ud3_log_kv(hw, " pref=", dv.old_pbase, 4);
      ud3_log_kv(hw, "/", dv.old_plimit, 4);
      ud3_log_kv(hw, " upper=", dv.old_ubase, 8);
      ud3_log_kv(hw, "/", dv.old_ulimit, 8);
      ud3_log(hw, "\n");
      for (k = 0; k < dv.nbars; k++) {
        ud3_log_kv(hw, "  bar@", dv.bars[k].off, 2);
        ud3_log_kv(hw, " size=", dv.bars[k].size, 10);
        ud3_log_kv(hw, " now=", dv.bars[k].old_addr, 10);
        ud3_log(hw, "\n");
      }
#ifndef UD3_QEMU_TEST
      if (dv.br_vid != VID_ATI) { ud3_log(hw, "  skip: root port is not an ATI/AMD bridge\n"); continue; }
#endif
      if (st->ndevs >= UD3_MAX_DEVS) { ud3_log(hw, "  skip: too many devices\n"); continue; }
      small_scan(hw, &dv);
      st->devs[st->ndevs++] = dv;
    }
  }
  if (st->ndevs == 0) {
    ud3_log(hw, "no device with an unplaced 64-bit prefetchable BAR of 4 GB or more\n");
    return UD3_NOTHING;
  }

  /* Layout: ascending, every BAR aligned to its own size, largest first. */
  cursor = align_up(top, SZ_16M);
  st->lo = 0;
  for (i = 0; i < st->ndevs; i++) {
    UD3_DEV *dv = &st->devs[i];
    uint64_t lo = 0, hi = 0;
    sort_bars_desc(dv);
    for (k = 0; k < dv->nbars; k++) {
      cursor = align_up(cursor, dv->bars[k].size);
      dv->bars[k].addr = cursor;
      if (k == 0 || cursor < lo) lo = cursor;
      cursor += dv->bars[k].size;
      hi = cursor - 1;
    }
    dv->win_lo = align_down(lo, SZ_1M);
    dv->win_hi = align_up(hi + 1, SZ_1M) - 1;
    cursor = dv->win_hi + 1;
    if (i == 0) st->lo = dv->win_lo;
    st->hi = dv->win_hi;
    for (k = 0; k < dv->nbars; k++) {
      ud3_log(hw, "  plan "); log_bdf(hw, dv->sec_bus, 0, 0);
      ud3_log_kv(hw, " bar@", dv->bars[k].off, 2);
      ud3_log_kv(hw, " -> ", dv->bars[k].addr, 10);
      ud3_log(hw, "\n");
    }
    ud3_log(hw, "  plan bridge "); log_bdf(hw, 0, dv->br_dev, dv->br_fn);
    ud3_log_kv(hw, " window ", dv->win_lo, 10);
    ud3_log_kv(hw, "..", dv->win_hi, 10);
    ud3_log(hw, "\n");
  }
  st->lo = align_down(st->lo, SZ_16M);
  st->hi = align_up(st->hi + 1, SZ_16M) - 1;
  if (st->lo < top || st->hi > UD3_CEILING) {
    ud3_log(hw, "error: layout does not fit between top of RAM and the 256 GB ceiling\n");
    return UD3_E_NOSPACE;
  }
  ud3_log_kv(hw, "64-bit range ", st->lo, 10);
  ud3_log_kv(hw, "..", st->hi, 10);
  ud3_log(hw, "\n");
  if (st->hi > 0xFFFFFFFFFULL)
    ud3_log(hw, "note: range extends past 64 GB (36 bits); some 990FX bridges may not decode that\n");

  /* A 32-bit BAR of the first device that firmware did place: used to pick the
   * northbridge window whose destination bits already reach the chipset. */
  for (d = 0x10; d <= 0x24; d += 4) {
    uint32_t lo = rd(hw, st->devs[0].sec_bus, 0, 0, d, 4);
    if (lo & 1) continue;
    if ((lo & 0x6) == 0x4) { d += 4; continue; }
    if (lo & 0xFFFFFFF0u) { route_addr = lo & 0xFFFFFFF0u; break; }
  }
#ifdef UD3_QEMU_TEST
  (void)route_addr; (void)rc; st->nb_needed = 0; st->gate_old = 3;
  small_plan(hw, st, env);
  st->planned = 1;
  return UD3_OK;
#endif
  rc = plan_nb_window(hw, st, route_addr);
  if (rc != UD3_OK) return rc;

  st->gate_old = rd(hw, 0, 0, 0, GATE_REG, 4);
  ud3_log_kv(hw, "gate 00:00.0[0x94]=", st->gate_old, 8);
  ud3_log(hw, "\n");
  small_plan(hw, st, env);
  st->planned = 1;
  return UD3_OK;
}

/* ------------------------------------------------- 32-bit memory and I/O BARs */
/*
 * A BIOS that gives up on a card leaves ALL of its BARs unplaced and the card
 * switched off. Linux places the small ones by itself; Windows reports Code 12.
 * So the driver also places the card's 32-bit memory BAR and I/O BAR, opens
 * the matching root port windows, and switches the card's decoding on, which
 * is the state a BIOS with native support hands over.
 *
 * Free space is found without probing any other device: root port windows are
 * exact, and every BAR of an on-board (bus 0) device is treated as occupying
 * 1 MB of memory or a whole 4 KB I/O block from its address.
 */
#define MAX_USED 128
#define SZ_4K 0x1000ULL

typedef struct { UD3_RANGE r[MAX_USED]; uint8_t soft[MAX_USED]; int n; } USED;

static void used_add(USED *u, uint64_t lo, uint64_t hi) {
  if (u->n < MAX_USED && lo <= hi) { u->r[u->n].lo = lo; u->r[u->n].hi = hi; u->soft[u->n] = 0; u->n++; }
}
/* An on-board BAR whose size is unknown (it is never probed). */
static void used_add_soft(USED *u, uint64_t lo) {
  if (u->n < MAX_USED) { u->r[u->n].lo = lo; u->r[u->n].hi = lo + SZ_1M - 1; u->soft[u->n] = 1; u->n++; }
}
/* Unknown-size entries are assumed to reach the next known item above them,
 * capped at 256 MB. Space directly after an on-board BAR is never handed out. */
static void used_harden(USED *u) {
  int i, j;
  for (i = 0; i < u->n; i++) {
    uint64_t next;
    if (!u->soft[i]) continue;
    next = u->r[i].lo + 0x10000000ULL;
    for (j = 0; j < u->n; j++)
      if (u->r[j].lo > u->r[i].lo && u->r[j].lo < next) next = u->r[j].lo;
    u->r[i].hi = next - 1;
  }
}
static int used_hits(const USED *u, uint64_t lo, uint64_t hi) {
  int i;
  for (i = 0; i < u->n; i++)
    if (u->r[i].lo <= hi && lo <= u->r[i].hi) return 1;
  return u->n >= MAX_USED;       /* list overflowed: refuse to allocate at all */
}

/* Size an unplaced 32-bit BAR (memory or I/O) with decoding off. */
static uint32_t size_bar32(const UD3_HW *hw, uint8_t b, uint8_t d, uint8_t f, uint8_t off, int io) {
  uint32_t old = rd(hw, b, d, f, off, 4), m;
  wr(hw, b, d, f, off, 4, 0xFFFFFFFF);
  m = rd(hw, b, d, f, off, 4);
  wr(hw, b, d, f, off, 4, old);
  if (io) { m &= 0xFFFC; if (!m) return 0; return (uint32_t)((~m + 1) & 0xFFFF); }
  m &= 0xFFFFFFF0u;
  if (!m) return 0;
  return ~m + 1;
}

/* Find the candidate's unplaced 32-bit memory BAR and I/O BAR. */
static void small_scan(const UD3_HW *hw, UD3_DEV *dv) {
  uint8_t off, s = dv->sec_bus;
  uint16_t cmd = (uint16_t)rd(hw, s, 0, 0, 0x04, 2);
  dv->m32_size = dv->io_size = 0; dv->m32_addr = dv->io_addr = 0; dv->small_applied = 0;
  dv->old_cmd = cmd;
  wr(hw, s, 0, 0, 0x04, 2, (uint32_t)(cmd & ~0x3u));
  for (off = 0x10; off <= 0x24; off += 4) {
    uint32_t lo = rd(hw, s, 0, 0, off, 4);
    if (lo & 1) {
      if ((lo & 0xFFFC) == 0 && dv->io_size == 0) { dv->io_size = size_bar32(hw, s, 0, 0, off, 1); dv->io_off = off; }
      continue;
    }
    if ((lo & 0x6) == 0x4) { off += 4; continue; }
    if (!(lo & 0x8) && (lo & 0xFFFFFFF0u) == 0 && dv->m32_size == 0) {
      dv->m32_size = size_bar32(hw, s, 0, 0, off, 0); dv->m32_off = off;
    }
  }
  wr(hw, s, 0, 0, 0x04, 2, cmd);
}

/* Record what bus 0 already uses below 4 GB (memory) and in I/O space. */
static void collect_used(const UD3_HW *hw, USED *mem, USED *io) {
  uint8_t d, f, nf, off;
  mem->n = io->n = 0;
  for (d = 0; d < 32; d++) {
    if (!present(hw, 0, d, 0)) continue;
    nf = fn_count(hw, 0, d);
    for (f = 0; f < nf; f++) {
      uint8_t hdr, last;
      if (!present(hw, 0, d, f)) continue;
      hdr = (uint8_t)(rd(hw, 0, d, f, 0x0E, 1) & 0x7F);
      if (hdr == 1) {
        uint32_t mb = rd(hw, 0, d, f, 0x20, 2), ml = rd(hw, 0, d, f, 0x22, 2);
        uint32_t pb = rd(hw, 0, d, f, 0x24, 2), pl = rd(hw, 0, d, f, 0x26, 2);
        uint64_t ub = rd(hw, 0, d, f, 0x28, 4), ul = rd(hw, 0, d, f, 0x2C, 4);
        uint32_t ib = rd(hw, 0, d, f, 0x1C, 1), il = rd(hw, 0, d, f, 0x1D, 1);
        uint32_t iu = rd(hw, 0, d, f, 0x30, 2), iv = rd(hw, 0, d, f, 0x32, 2);
        uint64_t lo, hi;
        lo = (uint64_t)(mb & 0xFFF0) << 16; hi = ((uint64_t)(ml & 0xFFF0) << 16) | 0xFFFFF;
        used_add(mem, lo, hi);
        if (!(pb & 1)) ub = ul = 0;                       /* 32-bit prefetchable window */
        lo = (ub << 32) | ((uint64_t)(pb & 0xFFF0) << 16); hi = (ul << 32) | ((uint64_t)(pl & 0xFFF0) << 16) | 0xFFFFF;
        if (lo < SZ_4G) used_add(mem, lo, hi);
        if ((ib & 0xF) != 1) iu = iv = 0;                 /* 16-bit I/O window */
        lo = ((uint64_t)iu << 16) | ((ib & 0xF0) << 8); hi = ((uint64_t)iv << 16) | ((il & 0xF0) << 8) | 0xFFF;
        used_add(io, lo, hi);
      }
      if (hdr > 1) continue;
      last = hdr == 1 ? 0x14 : 0x24;
      for (off = 0x10; off <= last; off += 4) {
        uint32_t lo = rd(hw, 0, d, f, off, 4);
        if (lo == 0xFFFFFFFF) continue;
        if (lo & 1) {
          uint32_t a = lo & 0xFFFC;
          if (a) used_add(io, a & ~0xFFFu, a | 0xFFF);
          continue;
        }
        if ((lo & 0x6) == 0x4) {
          uint32_t hi32 = rd(hw, 0, d, f, (uint8_t)(off + 4), 4);
          if (hi32 == 0 && (lo & 0xFFFFFFF0u)) used_add_soft(mem, lo & 0xFFFFFFF0u);
          off += 4;
          continue;
        }
        if (lo & 0xFFFFFFF0u) used_add_soft(mem, lo & 0xFFFFFFF0u);
      }
      {
        uint32_t rom = rd(hw, 0, d, f, hdr == 1 ? 0x38 : 0x30, 4);
        if (rom != 0xFFFFFFFF && (rom & 0xFFFFF800u)) used_add_soft(mem, rom & 0xFFFFF800u);
      }
    }
  }
}

/* Chipset ranges that are not BARs: MMCONFIG and the GART aperture. */
static void collect_chipset(const UD3_HW *hw, USED *mem) {
#ifndef UD3_QEMU_TEST
  uint64_t mmcfg = hw->rdmsr(hw->ctx, 0xC0010058u);
  uint32_t gctl = rd(hw, 0, NB_DEV, 3, 0x90, 4), gbase = rd(hw, 0, NB_DEV, 3, 0x94, 4);
  if (mmcfg & 1) {
    uint64_t base = mmcfg & 0x0000FFFFFFF00000ULL, size = SZ_1M << ((mmcfg >> 2) & 0xF);
    used_add(mem, base, base + size - 1);
    ud3_log_kv(hw, "  mmconfig ", base, 10); ud3_log_kv(hw, " size ", size, 9); ud3_log(hw, "\n");
  }
  if (gbase != 0xFFFFFFFF && (gbase & 0x7FFF)) {
    uint64_t base = (uint64_t)(gbase & 0x7FFF) << 25, size = 0x2000000ULL << ((gctl >> 1) & 7);
    used_add(mem, base, base + size - 1);
    ud3_log_kv(hw, "  gart aperture ", base, 10); ud3_log_kv(hw, " size ", size, 9); ud3_log(hw, "\n");
  }
#else
  (void)hw; (void)mem;
#endif
}

/* The enabled northbridge window that carries 32-bit MMIO to the chipset. */
static void low_nb_window(const UD3_HW *hw, uint64_t *lo, uint64_t *hi) {
#ifndef UD3_QEMU_TEST
  int n;
  uint32_t breg, lreg;
  uint64_t base, limit, best = 0;
  *lo = 1; *hi = 0;
  for (n = 0; n < NB_WINDOWS; n++) {
    decode_window(hw, n, &breg, &lreg, &base, &limit);
    if (!(breg & 3) || base >= SZ_4G || limit < base) continue;
    if (limit >= SZ_4G) limit = SZ_4G - 1;
    if (limit - base > best) { best = limit - base; *lo = base; *hi = limit; }
  }
#else
  (void)hw; *lo = 0x80000000ULL; *hi = 0xFDFFFFFFULL;
#endif
}

static void small_plan(const UD3_HW *hw, UD3_STATE *st, const UD3_ENV *env) {
  static USED mem, io;            /* static: keep these off the firmware stack */
  uint64_t lo, hi, a;
  int i, k, any = 0;

  for (i = 0; i < st->ndevs; i++) if (st->devs[i].m32_size || st->devs[i].io_size) any = 1;
  if (!any || env == 0) {
    for (i = 0; i < st->ndevs; i++) st->devs[i].m32_size = st->devs[i].io_size = 0;
    return;
  }

  collect_used(hw, &mem, &io);
  collect_chipset(hw, &mem);
  for (k = 0; k < env->nexcl; k++) used_add(&mem, env->excl[k].lo, env->excl[k].hi);
  used_harden(&mem);

  low_nb_window(hw, &lo, &hi);
  if (env->root32_hi > env->root32_lo) {
    if (env->root32_lo > lo) lo = env->root32_lo;
    if (env->root32_hi < hi) hi = env->root32_hi;
  }
  if (hi > 0xFDFFFFFFULL) hi = 0xFDFFFFFFULL;      /* stay clear of APIC, HPET, flash */
  ud3_log_kv(hw, "32-bit search ", lo, 8); ud3_log_kv(hw, "..", hi, 8);
  ud3_log_kv(hw, " used entries mem=", (uint64_t)mem.n, 2); ud3_log_kv(hw, " io=", (uint64_t)io.n, 2);
  ud3_log(hw, "\n");

  for (i = 0; i < st->ndevs; i++) {
    UD3_DEV *dv = &st->devs[i];
    uint16_t mb = (uint16_t)rd(hw, 0, dv->br_dev, dv->br_fn, 0x20, 2), ml = (uint16_t)rd(hw, 0, dv->br_dev, dv->br_fn, 0x22, 2);
    uint8_t ib = (uint8_t)rd(hw, 0, dv->br_dev, dv->br_fn, 0x1C, 1), il = (uint8_t)rd(hw, 0, dv->br_dev, dv->br_fn, 0x1D, 1);
    dv->old_mbase = mb; dv->old_mlimit = ml; dv->old_iobase = ib; dv->old_iolimit = il;
    dv->old_ioub = (uint16_t)rd(hw, 0, dv->br_dev, dv->br_fn, 0x30, 2);
    dv->old_iolu = (uint16_t)rd(hw, 0, dv->br_dev, dv->br_fn, 0x32, 2);

    if (dv->m32_size) {
      uint64_t block = dv->m32_size < SZ_1M ? SZ_1M : dv->m32_size;
      if ((mb & 0xFFF0) <= (ml & 0xFFF0)) {
        ud3_log(hw, "  "); log_bdf(hw, 0, dv->br_dev, dv->br_fn); ud3_log(hw, " memory window already open; 32-bit BAR left to the OS\n");
        dv->m32_size = 0;
      } else if ((block & (block - 1)) || hi < lo) {
        dv->m32_size = 0;
      } else {
        for (a = align_up(lo, block); a + block - 1 <= hi && a >= lo; a += block)
          if (!used_hits(&mem, a, a + block - 1)) break;
        if (a + block - 1 <= hi && a >= lo) {
          dv->m32_addr = (uint32_t)a;
          used_add(&mem, a, a + block - 1);
          ud3_log(hw, "  plan "); log_bdf(hw, dv->sec_bus, 0, 0);
          ud3_log_kv(hw, " bar@", dv->m32_off, 2); ud3_log_kv(hw, " size=", dv->m32_size, 8);
          ud3_log_kv(hw, " -> ", a, 8); ud3_log(hw, "\n");
        } else {
          ud3_log(hw, "  no free 32-bit block for "); log_bdf(hw, dv->sec_bus, 0, 0); ud3_log(hw, "; left to the OS\n");
          dv->m32_size = 0;
        }
      }
    }
    if (dv->io_size) {
      if ((ib & 0xF0) <= (il & 0xF0)) {
        ud3_log(hw, "  "); log_bdf(hw, 0, dv->br_dev, dv->br_fn); ud3_log(hw, " I/O window already open; I/O BAR left to the OS\n");
        dv->io_size = 0;
      } else if (dv->io_size > SZ_4K) {
        dv->io_size = 0;
      } else {
        for (a = 0x2000; a <= 0xF000; a += SZ_4K)
          if (!used_hits(&io, a, a + SZ_4K - 1)) break;
        if (a <= 0xF000) {
          dv->io_addr = (uint32_t)a;
          used_add(&io, a, a + SZ_4K - 1);
          ud3_log(hw, "  plan "); log_bdf(hw, dv->sec_bus, 0, 0);
          ud3_log_kv(hw, " io bar@", dv->io_off, 2); ud3_log_kv(hw, " size=", dv->io_size, 4);
          ud3_log_kv(hw, " -> ", a, 4); ud3_log(hw, "\n");
        } else {
          ud3_log(hw, "  no free I/O block for "); log_bdf(hw, dv->sec_bus, 0, 0); ud3_log(hw, "; left to the OS\n");
          dv->io_size = 0;
        }
      }
    }
  }
}

static int small_matches(const UD3_HW *hw, const UD3_DEV *dv) {
  uint8_t s = dv->sec_bus, bd = dv->br_dev, bf = dv->br_fn;
  if (dv->m32_size) {
    uint32_t block = dv->m32_size < SZ_1M ? (uint32_t)SZ_1M : dv->m32_size;
    if ((rd(hw, s, 0, 0, dv->m32_off, 4) & 0xFFFFFFF0u) != dv->m32_addr) return 0;
    if ((rd(hw, 0, bd, bf, 0x20, 2) & 0xFFF0) != ((dv->m32_addr >> 16) & 0xFFF0)) return 0;
    if ((rd(hw, 0, bd, bf, 0x22, 2) & 0xFFF0) != (((dv->m32_addr + block - 1) >> 16) & 0xFFF0)) return 0;
  }
  if (dv->io_size) {
    if ((rd(hw, s, 0, 0, dv->io_off, 4) & 0xFFFC) != dv->io_addr) return 0;
    if ((rd(hw, 0, bd, bf, 0x1C, 1) & 0xF0) != ((dv->io_addr >> 8) & 0xF0)) return 0;
    if ((rd(hw, 0, bd, bf, 0x1D, 1) & 0xF0) != ((dv->io_addr >> 8) & 0xF0)) return 0;
  }
  return 1;
}

static void small_write(const UD3_HW *hw, const UD3_DEV *dv) {
  uint8_t s = dv->sec_bus, bd = dv->br_dev, bf = dv->br_fn;
  uint16_t cmd = (uint16_t)rd(hw, s, 0, 0, 0x04, 2);
  wr(hw, s, 0, 0, 0x04, 2, (uint32_t)(cmd & ~0x3u));
  if (dv->m32_size) {
    uint32_t block = dv->m32_size < SZ_1M ? (uint32_t)SZ_1M : dv->m32_size;
    wr(hw, s, 0, 0, dv->m32_off, 4, dv->m32_addr);
    wr(hw, 0, bd, bf, 0x22, 2, ((dv->m32_addr + block - 1) >> 16) & 0xFFF0);
    wr(hw, 0, bd, bf, 0x20, 2, (dv->m32_addr >> 16) & 0xFFF0);
  }
  if (dv->io_size) {
    wr(hw, s, 0, 0, dv->io_off, 4, dv->io_addr);
    wr(hw, 0, bd, bf, 0x30, 2, 0);
    wr(hw, 0, bd, bf, 0x32, 2, 0);
    wr(hw, 0, bd, bf, 0x1D, 1, (dv->io_addr >> 8) & 0xF0);
    wr(hw, 0, bd, bf, 0x1C, 1, (dv->io_addr >> 8) & 0xF0);
  }
  wr(hw, s, 0, 0, 0x04, 2, cmd);
}

static void small_restore(const UD3_HW *hw, const UD3_DEV *dv) {
  uint8_t s = dv->sec_bus, bd = dv->br_dev, bf = dv->br_fn;
  wr(hw, s, 0, 0, 0x04, 2, dv->old_cmd);
  if (dv->m32_size) {
    wr(hw, 0, bd, bf, 0x20, 2, dv->old_mbase);
    wr(hw, 0, bd, bf, 0x22, 2, dv->old_mlimit);
    wr(hw, s, 0, 0, dv->m32_off, 4, 0);
  }
  if (dv->io_size) {
    wr(hw, 0, bd, bf, 0x1C, 1, dv->old_iobase);
    wr(hw, 0, bd, bf, 0x1D, 1, dv->old_iolimit);
    wr(hw, 0, bd, bf, 0x30, 2, dv->old_ioub);
    wr(hw, 0, bd, bf, 0x32, 2, dv->old_iolu);
    wr(hw, s, 0, 0, dv->io_off, 4, 0);
  }
}

/* Switch on exactly the decoders whose BARs are all placed now. */
static void small_enable(const UD3_HW *hw, const UD3_DEV *dv) {
  uint16_t cmd = (uint16_t)rd(hw, dv->sec_bus, 0, 0, 0x04, 2), want = cmd;
  if (dv->m32_size) want |= 0x2;
  if (dv->io_size) want |= 0x1;
  if (want != cmd) wr(hw, dv->sec_bus, 0, 0, 0x04, 2, want);
}

static void small_apply(const UD3_HW *hw, UD3_DEV *dv) {
  uint16_t bcmd;
  if (!dv->m32_size && !dv->io_size) return;
  small_write(hw, dv);
  if (!small_matches(hw, dv)) {
    small_restore(hw, dv);
    ud3_log(hw, "  "); log_bdf(hw, dv->sec_bus, 0, 0);
    ud3_log(hw, " 32-bit/I-O placement did not read back; undone, left to the OS\n");
    dv->m32_size = dv->io_size = 0;
    return;
  }
  bcmd = (uint16_t)rd(hw, 0, dv->br_dev, dv->br_fn, 0x04, 2);
  if ((bcmd & 0x7) != 0x7) wr(hw, 0, dv->br_dev, dv->br_fn, 0x04, 2, (uint32_t)(bcmd | 0x7));
  small_enable(hw, dv);
  dv->small_applied = 1;
  ud3_log(hw, "  "); log_bdf(hw, dv->sec_bus, 0, 0);
  if (dv->m32_size) ud3_log_kv(hw, " mem32 at ", dv->m32_addr, 8);
  if (dv->io_size) ud3_log_kv(hw, " io at ", dv->io_addr, 4);
  ud3_log_kv(hw, " cmd=", rd(hw, dv->sec_bus, 0, 0, 0x04, 2), 4);
  ud3_log(hw, "\n");
}

/* ------------------------------------------------------------------- applying */

static int bridge_matches(const UD3_HW *hw, const UD3_DEV *dv) {
  uint16_t pb = (uint16_t)rd(hw, 0, dv->br_dev, dv->br_fn, 0x24, 2);
  uint16_t pl = (uint16_t)rd(hw, 0, dv->br_dev, dv->br_fn, 0x26, 2);
  uint32_t ub = rd(hw, 0, dv->br_dev, dv->br_fn, 0x28, 4);
  uint32_t ul = rd(hw, 0, dv->br_dev, dv->br_fn, 0x2C, 4);
  return (pb & 0xFFF0) == (uint16_t)((dv->win_lo >> 16) & 0xFFF0) &&
         (pl & 0xFFF0) == (uint16_t)((dv->win_hi >> 16) & 0xFFF0) &&
         ub == (uint32_t)(dv->win_lo >> 32) && ul == (uint32_t)(dv->win_hi >> 32);
}

static void write_bridge(const UD3_HW *hw, const UD3_DEV *dv) {
  /* Limit side first keeps the window closed (base > limit) until the end. */
  wr(hw, 0, dv->br_dev, dv->br_fn, 0x2C, 4, (uint32_t)(dv->win_hi >> 32));
  wr(hw, 0, dv->br_dev, dv->br_fn, 0x26, 2, (uint32_t)(((dv->win_hi >> 16) & 0xFFF0) | 1));
  wr(hw, 0, dv->br_dev, dv->br_fn, 0x28, 4, (uint32_t)(dv->win_lo >> 32));
  wr(hw, 0, dv->br_dev, dv->br_fn, 0x24, 2, (uint32_t)(((dv->win_lo >> 16) & 0xFFF0) | 1));
}

static void restore_bridge(const UD3_HW *hw, const UD3_DEV *dv) {
  wr(hw, 0, dv->br_dev, dv->br_fn, 0x24, 2, dv->old_pbase);
  wr(hw, 0, dv->br_dev, dv->br_fn, 0x28, 4, dv->old_ubase);
  wr(hw, 0, dv->br_dev, dv->br_fn, 0x26, 2, dv->old_plimit);
  wr(hw, 0, dv->br_dev, dv->br_fn, 0x2C, 4, dv->old_ulimit);
}

static int bars_match(const UD3_HW *hw, const UD3_DEV *dv) {
  int k;
  for (k = 0; k < dv->nbars; k++) {
    uint32_t lo = rd(hw, dv->sec_bus, 0, 0, dv->bars[k].off, 4);
    uint32_t hi = rd(hw, dv->sec_bus, 0, 0, (uint8_t)(dv->bars[k].off + 4), 4);
    if (((((uint64_t)hi) << 32) | (lo & 0xFFFFFFF0u)) != dv->bars[k].addr) return 0;
  }
  return 1;
}

static void write_bars(const UD3_HW *hw, const UD3_DEV *dv, int restore) {
  uint16_t cmd = (uint16_t)rd(hw, dv->sec_bus, 0, 0, 0x04, 2);
  int k;
  wr(hw, dv->sec_bus, 0, 0, 0x04, 2, (uint32_t)(cmd & ~0x2u));   /* memory decode off */
  for (k = 0; k < dv->nbars; k++) {
    uint64_t a = restore ? dv->bars[k].old_addr : dv->bars[k].addr;
    wr(hw, dv->sec_bus, 0, 0, dv->bars[k].off, 4, (uint32_t)a);  /* type bits are read-only */
    wr(hw, dv->sec_bus, 0, 0, (uint8_t)(dv->bars[k].off + 4), 4, (uint32_t)(a >> 32));
  }
  wr(hw, dv->sec_bus, 0, 0, 0x04, 2, cmd);
}

/*
 * NVIDIA cards get their PCI subsystem ID from their own firmware when a BIOS
 * initialises them. A card the BIOS gave up on is left with subsystem 0, and
 * Windows then cannot match it to NVIDIA's driver package. NVIDIA GPUs expose
 * the subsystem ID as a writable alias at config offset 0x40 (envytools,
 * docs/hw/bus/pci.rst), which is how firmware sets it. Only a zero ID is ever
 * replaced, and only for device IDs listed here.
 */
static uint32_t nvidia_subsystem_for(uint16_t did) {
  switch (did) {
    case 0x15F8: return 0x118F10DEu;   /* Tesla P100 PCIe 16GB */
    default:     return 0;
  }
}

static void fix_subsystem(const UD3_HW *hw, const UD3_DEV *dv, int quiet) {
  uint32_t want, now;
  if (dv->dev_vid != 0x10DE) return;
  now = rd(hw, dv->sec_bus, 0, 0, 0x2C, 4);
  /* "Unset" is a subsystem vendor of 0x0000 or 0xFFFF. A real P100 that was
   * never initialised reads 0xFFFFFFFF here (seen on hardware); Windows then
   * reports it as SUBSYS_00000000. */
  if ((now & 0xFFFF) != 0x0000 && (now & 0xFFFF) != 0xFFFF) return;
  want = nvidia_subsystem_for(dv->dev_did);
  if (want == 0) {
    if (!quiet) { ud3_log(hw, "  "); log_bdf(hw, dv->sec_bus, 0, 0); ud3_log_kv(hw, " subsystem id is unset (", now, 8); ud3_log(hw, ") and this model is not in the table; left alone\n"); }
    return;
  }
  {
    uint32_t before = now;
    wr(hw, dv->sec_bus, 0, 0, 0x40, 4, want);
    now = rd(hw, dv->sec_bus, 0, 0, 0x2C, 4);
    if (!quiet || now != want) {
      ud3_log(hw, "  "); log_bdf(hw, dv->sec_bus, 0, 0);
      ud3_log_kv(hw, " subsystem id unset (", before, 8);
      ud3_log_kv(hw, "), wrote ", want, 8);
      ud3_log_kv(hw, " reads ", now, 8);
      ud3_log(hw, now == want ? " ok\n" : " NOT ACCEPTED\n");
    }
  }
}

static int apply_dev(const UD3_HW *hw, UD3_DEV *dv) {
  uint16_t bcmd;
  write_bars(hw, dv, 0);
  write_bridge(hw, dv);
  if (!bridge_matches(hw, dv) || !bars_match(hw, dv)) {
    ud3_log(hw, "  error: "); log_bdf(hw, 0, dv->br_dev, dv->br_fn);
    ud3_log(hw, " or its device did not accept the 64-bit layout; rolled back\n");
    restore_bridge(hw, dv);
    write_bars(hw, dv, 1);
    return UD3_E_BRIDGE;
  }
  bcmd = (uint16_t)rd(hw, 0, dv->br_dev, dv->br_fn, 0x04, 2);
  if ((bcmd & 0x6) != 0x6) wr(hw, 0, dv->br_dev, dv->br_fn, 0x04, 2, (uint32_t)(bcmd | 0x6));
  dv->applied = 1;
  ud3_log(hw, "  placed "); log_bdf(hw, dv->sec_bus, 0, 0);
  ud3_log_kv(hw, " window ", dv->win_lo, 10);
  ud3_log_kv(hw, "..", dv->win_hi, 10);
  ud3_log_kv(hw, " bridge reads pref=", rd(hw, 0, dv->br_dev, dv->br_fn, 0x24, 2), 4);
  ud3_log_kv(hw, "/", rd(hw, 0, dv->br_dev, dv->br_fn, 0x26, 2), 4);
  ud3_log(hw, (rd(hw, 0, dv->br_dev, dv->br_fn, 0x24, 2) & 1) ? " (64-bit flag set)\n" : " (64-bit flag NOT set)\n");
  fix_subsystem(hw, dv, 0);
  small_apply(hw, dv);
  return UD3_OK;
}

static int apply_chipset(const UD3_HW *hw, UD3_STATE *st, int quiet) {
  uint32_t g;
#ifdef UD3_QEMU_TEST
  (void)hw; (void)st; (void)quiet; (void)g;
  return UD3_OK;
#endif
  if (st->nb_needed) {
    uint8_t bo = (uint8_t)(0x80 + 8 * st->nb_slot), lo = (uint8_t)(bo + 4);
    if (rd(hw, 0, NB_DEV, NB_FN, bo, 4) != st->nb_base_reg ||
        rd(hw, 0, NB_DEV, NB_FN, lo, 4) != st->nb_limit_reg) {
      wr(hw, 0, NB_DEV, NB_FN, bo, 4, 0);                       /* disable while changing */
      wr(hw, 0, NB_DEV, NB_FN, lo, 4, st->nb_limit_reg);
      wr(hw, 0, NB_DEV, NB_FN, bo, 4, st->nb_base_reg);         /* enable bits go last */
      if (!quiet) ud3_log(hw, "  northbridge window written\n");
    }
    if (rd(hw, 0, NB_DEV, NB_FN, bo, 4) != st->nb_base_reg ||
        rd(hw, 0, NB_DEV, NB_FN, lo, 4) != st->nb_limit_reg) {
      ud3_log(hw, "  error: northbridge window did not read back\n");
      return UD3_E_VERIFY;
    }
  }
  g = rd(hw, 0, 0, 0, GATE_REG, 4);
  if ((g & 3) != 3) {
    wr(hw, 0, 0, 0, GATE_REG, 4, g | 3);
    if (!quiet) ud3_log(hw, "  gate opened\n");
  }
  if ((rd(hw, 0, 0, 0, GATE_REG, 4) & 3) != 3) {
    ud3_log(hw, "  error: gate bits did not stick\n");
    return UD3_E_VERIFY;
  }
  return UD3_OK;
}

int ud3_apply(const UD3_HW *hw, UD3_STATE *st) {
  int i, placed = 0, rc;
  if (!st->planned) return UD3_NOTHING;
  for (i = 0; i < st->ndevs; i++)
    if (apply_dev(hw, &st->devs[i]) == UD3_OK) placed++;
  if (!placed) return UD3_E_BRIDGE;
  rc = apply_chipset(hw, st, 0);
  if (rc != UD3_OK) return rc;
  st->applied = 1;
  ud3_log_kv(hw, "applied, devices placed=", (uint64_t)placed, 1);
  ud3_log(hw, "\n");
  return UD3_OK;
}

int ud3_refresh(const UD3_HW *hw, UD3_STATE *st) {
  int i, fixed = 0, rc;
  if (!st->applied) return UD3_NOTHING;
  for (i = 0; i < st->ndevs; i++) {
    UD3_DEV *dv = &st->devs[i];
    if (!dv->applied) continue;
    if (!present(hw, dv->sec_bus, 0, 0)) continue;
    if (!bars_match(hw, dv)) { write_bars(hw, dv, 0); fixed++; }
    if (!bridge_matches(hw, dv)) { write_bridge(hw, dv); fixed++; }
    fix_subsystem(hw, dv, 1);
    if (dv->small_applied && !small_matches(hw, dv)) { small_write(hw, dv); small_enable(hw, dv); fixed++; }
  }
  rc = apply_chipset(hw, st, 1);
  if (fixed) { ud3_log_kv(hw, "refresh rewrote device/bridge registers: ", (uint64_t)fixed, 1); ud3_log(hw, "\n"); }
  return rc;
}

/* ----------------------------------------------------------------------- DSDT */

static long find_name32(const uint8_t *t, uint32_t len, const char *name, int *count) {
  uint32_t i;
  long at = -1;
  *count = 0;
  for (i = 36; i + 10 <= len; i++) {
    if (t[i] == 0x08 && t[i + 1] == (uint8_t)name[0] && t[i + 2] == (uint8_t)name[1] &&
        t[i + 3] == (uint8_t)name[2] && t[i + 4] == (uint8_t)name[3] && t[i + 5] == 0x0C) {
      if (at < 0) at = (long)i;
      (*count)++;
    }
  }
  return at;
}

static void put32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

int ud3_patch_dsdt(const UD3_HW *hw, uint8_t *t, uint32_t len, uint64_t lo, uint64_t hi) {
  static const char *names[6] = { "MABL", "MABH", "MALL", "MALH", "MAML", "MAMH" };
  uint64_t length = hi - lo + 1;
  uint32_t vals[6];
  long at[6];
  uint32_t i;
  uint8_t sum = 0;
  int n;

  if (len < 36 || t[0] != 'D' || t[1] != 'S' || t[2] != 'D' || t[3] != 'T') {
    ud3_log(hw, "dsdt: bad signature\n");
    return UD3_E_VERIFY;
  }
  vals[0] = (uint32_t)lo;     vals[1] = (uint32_t)(lo >> 32);
  vals[2] = (uint32_t)length; vals[3] = (uint32_t)(length >> 32);
  vals[4] = (uint32_t)hi;     vals[5] = (uint32_t)(hi >> 32);
  for (i = 0; i < 6; i++) {
    at[i] = find_name32(t, len, names[i], &n);
    if (n != 1) {
      ud3_log(hw, "dsdt: variable "); ud3_log(hw, names[i]);
      ud3_log(hw, " not found exactly once as a 32-bit Name; table left unchanged\n");
      return UD3_E_VERIFY;
    }
  }
  for (i = 0; i < 6; i++) put32(t + at[i] + 6, vals[i]);
  t[9] = 0;
  for (i = 0; i < len; i++) sum = (uint8_t)(sum + t[i]);
  t[9] = (uint8_t)(0x100 - sum);
  ud3_log_kv(hw, "dsdt: 64-bit window set to ", lo, 10);
  ud3_log_kv(hw, "..", hi, 10);
  ud3_log(hw, "\n");
  return UD3_OK;
}
