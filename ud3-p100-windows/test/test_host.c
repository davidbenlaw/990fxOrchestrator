/*
 * test_host.c : unit tests for ud3core.c on a simulated 990FX machine.
 * Build: cc -Wall -Wextra -O1 -o test_host test_host.c ud3core.c && ./test_host [dsdt.aml]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ud3core.h"

typedef struct {
  int used;
  uint8_t bus, dev, fn;
  uint8_t cfg[256];
  uint8_t wmask[256];   /* 1 bits are writable */
  int writes;
} SimDev;

typedef struct {
  SimDev devs[24];
  int ndevs;
  uint64_t syscfg, tom2;
  int msr_reads;
  int writes;
  char log[16384];
} Sim;

static SimDev *find(Sim *s, uint8_t b, uint8_t d, uint8_t f) {
  int i;
  for (i = 0; i < s->ndevs; i++)
    if (s->devs[i].bus == b && s->devs[i].dev == d && s->devs[i].fn == f) return &s->devs[i];
  return NULL;
}

static uint32_t sim_read(void *ctx, uint8_t b, uint8_t d, uint8_t f, uint8_t off, uint8_t w) {
  SimDev *x = find((Sim *)ctx, b, d, f);
  uint32_t v = 0;
  int i;
  if (!x) return w == 4 ? 0xFFFFFFFFu : (w == 2 ? 0xFFFF : 0xFF);
  for (i = 0; i < w; i++) v |= (uint32_t)x->cfg[(uint8_t)(off + i)] << (8 * i);
  return v;
}

static void sim_write(void *ctx, uint8_t b, uint8_t d, uint8_t f, uint8_t off, uint8_t w, uint32_t v) {
  Sim *s = (Sim *)ctx;
  SimDev *x = find(s, b, d, f);
  int i;
  s->writes++;
  if (!x) return;
  x->writes++;
  for (i = 0; i < w; i++) {
    uint8_t o = (uint8_t)(off + i), m = x->wmask[o];
    x->cfg[o] = (uint8_t)((x->cfg[o] & ~m) | ((v >> (8 * i)) & m));
    /* NVIDIA GPUs: 0x40..0x43 is a writable alias of the subsystem ID at 0x2C */
    if (x->cfg[0] == 0xDE && x->cfg[1] == 0x10 && x->cfg[0x0E] == 0 && o >= 0x40 && o <= 0x43)
      x->cfg[o - 0x14] = x->cfg[o];
  }
}

static uint64_t sim_rdmsr(void *ctx, uint32_t msr) {
  Sim *s = (Sim *)ctx;
  s->msr_reads++;
  if (msr == 0xC0010010u) return s->syscfg;
  if (msr == 0xC001001Du) return s->tom2;
  if (msr == 0xC0010058u) return 0xE0000000ULL | (8 << 2) | 1;     /* MMCONFIG at 0xE0000000, 256 MB */
  fprintf(stderr, "unexpected MSR %#x\n", msr);
  exit(2);
}

static void sim_log(void *ctx, const char *t) {
  Sim *s = (Sim *)ctx;
  size_t n = strlen(s->log);
  if (n + strlen(t) + 1 < sizeof(s->log)) strcpy(s->log + n, t);
}

static void put(SimDev *x, int off, uint32_t v, int w) {
  int i;
  for (i = 0; i < w; i++) x->cfg[off + i] = (uint8_t)(v >> (8 * i));
}
static void mask(SimDev *x, int off, uint32_t v, int w) {
  int i;
  for (i = 0; i < w; i++) x->wmask[off + i] = (uint8_t)(v >> (8 * i));
}

static SimDev *add(Sim *s, uint8_t b, uint8_t d, uint8_t f, uint16_t vid, uint16_t did, uint8_t hdr) {
  SimDev *x = &s->devs[s->ndevs++];
  memset(x, 0, sizeof(*x));
  x->used = 1; x->bus = b; x->dev = d; x->fn = f;
  put(x, 0, ((uint32_t)did << 16) | vid, 4);
  x->cfg[0x0E] = hdr;
  mask(x, 0x04, 0x0007, 2);
  return x;
}

/* bridge64: 0 = no 64-bit prefetchable support (upper regs read-only zero),
 *           1 = supported and reported (low nibble reads 1),
 *           2 = supported, low nibble writable (the upstream quirk case) */
static SimDev *add_port(Sim *s, uint8_t d, uint8_t f, uint16_t did, uint8_t sec, int bridge64) {
  SimDev *x = add(s, 0, d, f, 0x1002, did, 0x01);
  x->cfg[0x19] = sec; x->cfg[0x1A] = sec;
  put(x, 0x24, 0xFFF0, 2); put(x, 0x26, 0x0000, 2);     /* closed window */
  mask(x, 0x24, 0xFFF0, 2); mask(x, 0x26, 0xFFF0, 2);
  if (bridge64 == 1) { x->cfg[0x24] |= 1; x->cfg[0x26] |= 1; }
  if (bridge64 == 2) { mask(x, 0x24, 0xFFF1, 2); mask(x, 0x26, 0xFFF1, 2); }
  if (bridge64) { mask(x, 0x28, 0xFFFFFFFF, 4); mask(x, 0x2C, 0xFFFFFFFF, 4); }
  put(x, 0x20, 0xFFF0, 2); put(x, 0x22, 0x0000, 2); mask(x, 0x20, 0xFFF0, 2); mask(x, 0x22, 0xFFF0, 2);   /* closed */
  put(x, 0x1C, 0xF1, 1); put(x, 0x1D, 0x01, 1); mask(x, 0x1C, 0xF0, 1); mask(x, 0x1D, 0xF0, 1);           /* closed */
  mask(x, 0x30, 0xFFFF, 2); mask(x, 0x32, 0xFFFF, 2);
  x->cfg[0x04] = 0x07;
  return x;
}

static SimDev *add_p100(Sim *s, uint8_t bus, uint32_t bar0) {
  SimDev *x = add(s, bus, 0, 0, 0x10DE, 0x15F8, 0x00);
  (void)bar0;                                                           /* real BIOS leaves it unplaced */
  put(x, 0x10, 0, 4);           mask(x, 0x10, 0xFF000000, 4);          /* 16 MB, 32-bit */
  put(x, 0x14, 0x0000000C, 4);  mask(x, 0x14, 0x00000000, 4);          /* 16 GB, 64-bit pref */
  put(x, 0x18, 0, 4);           mask(x, 0x18, 0xFFFFFFFC, 4);
  put(x, 0x1C, 0x0000000C, 4);  mask(x, 0x1C, 0xFE000000, 4);          /* 32 MB, 64-bit pref */
  put(x, 0x20, 0, 4);           mask(x, 0x20, 0xFFFFFFFF, 4);
  put(x, 0x24, 0x00000001, 4);  mask(x, 0x24, 0x0000FF80, 4);          /* I/O */
  mask(x, 0x40, 0xFFFFFFFF, 4);                                         /* subsystem alias, ID starts at 0 */
  x->cfg[0x04] = 0x00;                                                  /* switched off, as the BIOS leaves it */
  return x;
}

static void machine(Sim *s, uint64_t tom2, int bridge64, int win1_used, int amd) {
  SimDev *x;
  memset(s, 0, sizeof(*s));
  s->syscfg = 1u << 21; s->tom2 = tom2;
  x = add(s, 0, 0, 0, amd ? 0x1002 : 0x8086, 0x5A14, 0x00);
  mask(x, 0x94, 0xFFFFFFFF, 4);
  add(s, 0, 0x14, 0, 0x1002, 0x4385, 0x80);                    /* SMBus, multi-function device */
  add(s, 0, 0x18, 0, amd ? 0x1022 : 0x8086, 0x1600, 0x80);     /* CPU function 0, multi-function */
  x = add(s, 0, 0x18, 1, amd ? 0x1022 : 0x8086, 0x1601, 0x00);
  mask(x, 0x80, 0xFFFFFFFF, 4); mask(x, 0x84, 0xFFFFFFFF, 4);
  mask(x, 0x88, 0xFFFFFFFF, 4); mask(x, 0x8C, 0xFFFFFFFF, 4);
  mask(x, 0x90, 0xFFFFFFFF, 4); mask(x, 0x94, 0xFFFFFFFF, 4);
  put(x, 0x80, 0x00C00003, 4); put(x, 0x84, 0x00FFFF10, 4);   /* 0xC0000000..0xFFFFFFFF, DstLink 1 */
  if (win1_used) { put(x, 0x88, 0x00B00003, 4); put(x, 0x8C, 0x00BFFF10, 4); }
  add_port(s, 0x02, 0, 0x5A16, 1, bridge64);
  add_port(s, 0x0B, 0, 0x5A1F, 4, bridge64);
  add_p100(s, 1, 0xD3000000);
  add_p100(s, 4, 0xD4000000);
  /* display adapter behind a third port, fully placed by firmware */
  x = add_port(s, 0x04, 0, 0x5A18, 2, bridge64);
  put(x, 0x24, 0xC001, 2); put(x, 0x26, 0xD1F1, 2);            /* pref   0xC0000000..0xD1FFFFFF */
  put(x, 0x20, 0xD200, 2); put(x, 0x22, 0xD2F0, 2);            /* memory 0xD2000000..0xD2FFFFFF */
  put(x, 0x1C, 0xE1, 1);   put(x, 0x1D, 0xE1, 1);              /* I/O    0xE000..0xEFFF */
  x = add(s, 2, 0, 0, 0x10DE, 0x1287, 0x00);
  put(x, 0x10, 0xFD000000, 4); mask(x, 0x10, 0xFF000000, 4);
  put(x, 0x14, 0xC000000C, 4); mask(x, 0x14, 0xF8000000, 4);
  put(x, 0x18, 0, 4);          mask(x, 0x18, 0xFFFFFFFF, 4);
  put(x, 0x1C, 0xD000000C, 4); mask(x, 0x1C, 0xFE000000, 4);
  put(x, 0x20, 0, 4);          mask(x, 0x20, 0xFFFFFFFF, 4);
  put(x, 0x2C, 0x84A51043, 4); put(x, 0x40, 0x84A51043, 4); mask(x, 0x40, 0xFFFFFFFF, 4);
  x->cfg[0x04] = 0x07;
  /* on-board devices on bus 0 */
  x = add(s, 0, 0x11, 0, 0x1002, 0x4391, 0x00);                /* SATA: I/O BARs in 0xF000, memory at 0xFE50B000 */
  put(x, 0x10, 0xF091, 4); put(x, 0x14, 0xF081, 4); put(x, 0x24, 0xFE50B000, 4);
  x = add(s, 0, 0x12, 0, 0x1002, 0x4397, 0x00);                /* USB */
  put(x, 0x10, 0xFE50A000, 4);
  x = add(s, 0, 0x14, 2, 0x1002, 0x4383, 0x00);                /* audio, 64-bit BAR below 4 GB */
  put(x, 0x10, 0xFE500004, 4);
  x = add(s, 0, 0x13, 0, 0x1002, 0x4397, 0x00);                /* on-board device with a large BAR at 0xDA000000 */
  put(x, 0x10, 0xDA000000, 4);
  x = add(s, 0, 0x18, 3, 0x1022, 0x1603, 0x00);                /* CPU misc: GART aperture base/size */
  put(x, 0x90, 0x00000002, 4); put(x, 0x94, 0x0000006A, 4);    /* base 0xD4000000, 64 MB */
}

static UD3_HW hw_for(Sim *s) {
  UD3_HW hw;
  hw.ctx = s; hw.pci_read = sim_read; hw.pci_write = sim_write; hw.rdmsr = sim_rdmsr; hw.log = sim_log;
  return hw;
}

static int fails = 0;
#define CHECK(cond) do { if (!(cond)) { printf("    FAIL line %d: %s\n", __LINE__, #cond); fails++; } } while (0)

static uint64_t bar64(Sim *s, uint8_t bus, int off) {
  return ((uint64_t)sim_read(s, bus, 0, 0, (uint8_t)(off + 4), 4) << 32) | (sim_read(s, bus, 0, 0, (uint8_t)off, 4) & ~0xFu);
}

static void t_dual_16g(void) {
  Sim s; UD3_STATE st; UD3_HW hw;
  printf("dual P100, 16 GB RAM, bridges report 64-bit\n");
  machine(&s, 0x440000000ULL, 1, 0, 1); hw = hw_for(&s);
  s.writes = 0;
  CHECK(ud3_plan(&hw, &st, 0x440000000ULL, NULL) == UD3_OK);
  /* Planning may only write BAR sizing probes and command toggles, all restored. */
  CHECK(bar64(&s, 1, 0x14) == 0 && bar64(&s, 1, 0x1C) == 0);
  CHECK(sim_read(&s, 0, 0x18, 1, 0x88, 4) == 0 && sim_read(&s, 0, 0, 0, 0x94, 4) == 0);
  CHECK(sim_read(&s, 1, 0, 0, 0x04, 2) == 0x00);
  CHECK(st.ndevs == 2 && st.nb_slot == 1 && st.nb_needed == 1);
  CHECK(ud3_apply(&hw, &st) == UD3_OK);
  CHECK(bar64(&s, 1, 0x14) == 0x800000000ULL);
  CHECK(bar64(&s, 1, 0x1C) == 0xC00000000ULL);
  CHECK(bar64(&s, 4, 0x14) == 0x1000000000ULL);
  CHECK(bar64(&s, 4, 0x1C) == 0x1400000000ULL);
  CHECK(sim_read(&s, 1, 0, 0, 0x10, 4) == 0);                    /* without env, BAR0 is left alone */
  CHECK(sim_read(&s, 1, 0, 0, 0x14, 4) == 0x0000000C);           /* type bits intact */
  CHECK(sim_read(&s, 0, 2, 0, 0x24, 2) == 0x0001 && sim_read(&s, 0, 2, 0, 0x28, 4) == 0x8);
  CHECK(sim_read(&s, 0, 2, 0, 0x26, 2) == 0x01F1 && sim_read(&s, 0, 2, 0, 0x2C, 4) == 0xC);
  CHECK(sim_read(&s, 0, 0xB, 0, 0x28, 4) == 0x10 && sim_read(&s, 0, 0xB, 0, 0x2C, 4) == 0x14);
  CHECK(st.lo == 0x800000000ULL && st.hi == 0x1401FFFFFFULL);
  CHECK(sim_read(&s, 0, 0x18, 1, 0x88, 4) == 0x08000003);
  CHECK(sim_read(&s, 0, 0x18, 1, 0x8C, 4) == 0x1401FF10);        /* DstLink copied from window 0 */
  CHECK(sim_read(&s, 0, 0x18, 1, 0x80, 4) == 0x00C00003);        /* window 0 untouched */
  CHECK(sim_read(&s, 0, 0, 0, 0x94, 4) == 3);
  CHECK(sim_read(&s, 1, 0, 0, 0x04, 2) == 0x00);
  /* un-initialised P100s get the retail subsystem ID; nothing else changes */
  CHECK(sim_read(&s, 1, 0, 0, 0x2C, 4) == 0x118F10DE && sim_read(&s, 4, 0, 0, 0x2C, 4) == 0x118F10DE);
  CHECK(sim_read(&s, 2, 0, 0, 0x2C, 4) == 0x84A51043);
  /* the display adapter and its port were never written, in plan or apply */
  CHECK(find(&s, 2, 0, 0)->writes == 0 && find(&s, 0, 4, 0)->writes == 0);
  CHECK(st.ndevs == 2);
  /* refresh after firmware wipes the northbridge window and the gate */
  sim_write(&s, 0, 0x18, 1, 0x88, 4, 0); sim_write(&s, 0, 0x18, 1, 0x8C, 4, 0);
  sim_write(&s, 0, 0, 0, 0x94, 4, 0);
  CHECK(ud3_refresh(&hw, &st) == UD3_OK);
  CHECK(sim_read(&s, 0, 0x18, 1, 0x88, 4) == 0x08000003 && sim_read(&s, 0, 0, 0, 0x94, 4) == 3);
  /* refresh restores a subsystem ID that went back to zero */
  sim_write(&s, 1, 0, 0, 0x40, 4, 0);
  CHECK(sim_read(&s, 1, 0, 0, 0x2C, 4) == 0);
  CHECK(ud3_refresh(&hw, &st) == UD3_OK && sim_read(&s, 1, 0, 0, 0x2C, 4) == 0x118F10DE);
  /* refresh with nothing changed writes nothing */
  s.writes = 0;
  CHECK(ud3_refresh(&hw, &st) == UD3_OK && s.writes == 0);
  /* a second plan finds nothing left to do */
  { UD3_STATE st2; CHECK(ud3_plan(&hw, &st2, 0x440000000ULL, NULL) == UD3_NOTHING); }
}

static void t_dual_32g(void) {
  Sim s; UD3_STATE st; UD3_HW hw;
  printf("dual P100, 32 GB RAM (RAM ends above 0x800000000)\n");
  machine(&s, 0x840000000ULL, 1, 0, 1); hw = hw_for(&s);
  CHECK(ud3_plan(&hw, &st, 0x83F000000ULL, NULL) == UD3_OK);           /* TOM2 higher than memmap */
  CHECK(ud3_apply(&hw, &st) == UD3_OK);
  CHECK(bar64(&s, 1, 0x14) == 0xC00000000ULL);                   /* never inside RAM */
  CHECK(bar64(&s, 1, 0x1C) == 0x1000000000ULL);
  CHECK(bar64(&s, 4, 0x14) == 0x1400000000ULL);
  CHECK(st.lo >= 0x840000000ULL);
  CHECK(strstr(s.log, "past 64 GB") != NULL);
}

static void t_keep_subsystem(void) {
  Sim s; UD3_STATE st; UD3_HW hw;
  printf("a card that already has a subsystem ID keeps it\n");
  machine(&s, 0x440000000ULL, 1, 0, 1); hw = hw_for(&s);
  sim_write(&s, 1, 0, 0, 0x40, 4, 0x11F810DE);
  find(&s, 1, 0, 0)->writes = 0;
  CHECK(ud3_plan(&hw, &st, 0x440000000ULL, NULL) == UD3_OK && ud3_apply(&hw, &st) == UD3_OK);
  CHECK(sim_read(&s, 1, 0, 0, 0x2C, 4) == 0x11F810DE);
  CHECK(sim_read(&s, 4, 0, 0, 0x2C, 4) == 0x118F10DE);
}

static void t_subsystem_all_ones(void) {
  Sim s; UD3_STATE st; UD3_HW hw;
  printf("an un-initialised card whose subsystem ID reads 0xFFFFFFFF (as on real hardware)\n");
  machine(&s, 0x440000000ULL, 1, 0, 1); hw = hw_for(&s);
  sim_write(&s, 1, 0, 0, 0x40, 4, 0xFFFFFFFF);
  sim_write(&s, 4, 0, 0, 0x40, 4, 0xFFFFFFFF);
  CHECK(sim_read(&s, 1, 0, 0, 0x2C, 4) == 0xFFFFFFFF);
  CHECK(ud3_plan(&hw, &st, 0x440000000ULL, NULL) == UD3_OK && ud3_apply(&hw, &st) == UD3_OK);
  CHECK(sim_read(&s, 1, 0, 0, 0x2C, 4) == 0x118F10DE && sim_read(&s, 4, 0, 0, 0x2C, 4) == 0x118F10DE);
  CHECK(strstr(s.log, "subsystem id unset (0xffffffff), wrote 0x118f10de reads 0x118f10de ok") != NULL);
}

static UD3_ENV test_env(void) {
  UD3_ENV e;
  memset(&e, 0, sizeof(e));
  e.root32_lo = 0xC0000000ULL; e.root32_hi = 0xFFFFFFFFULL;
  e.excl[0].lo = 0xD3000000ULL; e.excl[0].hi = 0xD3000FFFULL;      /* a firmware-reserved page */
  e.nexcl = 1;
  return e;
}

static void t_small_bars(void) {
  Sim s; UD3_STATE st; UD3_HW hw; UD3_ENV env = test_env();
  printf("32-bit memory BAR and I/O BAR: placed in free space, card switched on\n");
  machine(&s, 0x440000000ULL, 1, 0, 1); hw = hw_for(&s);
  CHECK(ud3_plan(&hw, &st, 0x440000000ULL, &env) == UD3_OK);
  CHECK(sim_read(&s, 1, 0, 0, 0x10, 4) == 0 && sim_read(&s, 1, 0, 0, 0x04, 2) == 0);   /* plan wrote nothing lasting */
  CHECK(ud3_apply(&hw, &st) == UD3_OK);
  /* free 16 MB blocks: 0xC0..0xD2 display card, 0xD3 firmware page, 0xD4..0xD7 GART, so 0xD8 and 0xD9 */
  CHECK(sim_read(&s, 1, 0, 0, 0x10, 4) == 0xD8000000);
  CHECK(sim_read(&s, 4, 0, 0, 0x10, 4) == 0xD9000000);
  CHECK(sim_read(&s, 0, 2, 0, 0x20, 2) == 0xD800 && sim_read(&s, 0, 2, 0, 0x22, 2) == 0xD8F0);
  CHECK(sim_read(&s, 0, 0xB, 0, 0x20, 2) == 0xD900 && sim_read(&s, 0, 0xB, 0, 0x22, 2) == 0xD9F0);
  /* I/O: 0xE000 display port, 0xF000 SATA, so the first two free blocks from 0x2000 */
  CHECK((sim_read(&s, 1, 0, 0, 0x24, 4) & 0xFFFC) == 0x2000 && (sim_read(&s, 4, 0, 0, 0x24, 4) & 0xFFFC) == 0x3000);
  CHECK(sim_read(&s, 0, 2, 0, 0x1C, 1) == 0x21 && sim_read(&s, 0, 2, 0, 0x1D, 1) == 0x21);
  CHECK(sim_read(&s, 1, 0, 0, 0x04, 2) == 0x0003 && sim_read(&s, 4, 0, 0, 0x04, 2) == 0x0003);
  /* 64-bit work is unchanged */
  CHECK(bar64(&s, 1, 0x14) == 0x800000000ULL && bar64(&s, 4, 0x1C) == 0x1400000000ULL);
  /* nothing else on the machine was written */
  CHECK(find(&s, 2, 0, 0)->writes == 0 && find(&s, 0, 4, 0)->writes == 0);
  CHECK(find(&s, 0, 0x11, 0)->writes == 0 && find(&s, 0, 0x12, 0)->writes == 0 && find(&s, 0, 0x14, 2)->writes == 0);
  CHECK(find(&s, 0, 0x13, 0)->writes == 0);
  /* refresh restores a clobbered memory window and BAR */
  sim_write(&s, 0, 2, 0, 0x20, 2, 0xFFF0); sim_write(&s, 0, 2, 0, 0x22, 2, 0); sim_write(&s, 1, 0, 0, 0x10, 4, 0);
  CHECK(ud3_refresh(&hw, &st) == UD3_OK);
  CHECK(sim_read(&s, 1, 0, 0, 0x10, 4) == 0xD8000000 && sim_read(&s, 0, 2, 0, 0x20, 2) == 0xD800);
  s.writes = 0;
  CHECK(ud3_refresh(&hw, &st) == UD3_OK && s.writes == 0);
}

static void t_small_after_onboard_bar(void) {
  Sim s; UD3_STATE st; UD3_HW hw; UD3_ENV env = test_env();
  printf("space right after an on-board BAR of unknown size is never used\n");
  machine(&s, 0x440000000ULL, 1, 0, 1); hw = hw_for(&s);
  /* take away the two obvious free blocks so the allocator must look past 0xDA000000 */
  env.excl[1].lo = 0xD8000000ULL; env.excl[1].hi = 0xD9FFFFFFULL; env.nexcl = 2;
  CHECK(ud3_plan(&hw, &st, 0x440000000ULL, &env) == UD3_OK && ud3_apply(&hw, &st) == UD3_OK);
  /* 0xDA000000 is an on-board BAR: blocked up to the next known item (MMCONFIG at 0xE0000000),
   * MMCONFIG runs to 0xEFFFFFFF, so the first usable block is 0xF0000000 */
  CHECK(sim_read(&s, 1, 0, 0, 0x10, 4) == 0xF0000000);
  CHECK(sim_read(&s, 4, 0, 0, 0x10, 4) == 0xF1000000);
}

static void t_small_window_open(void) {
  Sim s; UD3_STATE st; UD3_HW hw; UD3_ENV env = test_env();
  printf("root port memory window already open: 32-bit BAR left alone\n");
  machine(&s, 0x440000000ULL, 1, 0, 1); hw = hw_for(&s);
  sim_write(&s, 0, 2, 0, 0x20, 2, 0xDA00); sim_write(&s, 0, 2, 0, 0x22, 2, 0xDAF0);
  CHECK(ud3_plan(&hw, &st, 0x440000000ULL, &env) == UD3_OK && ud3_apply(&hw, &st) == UD3_OK);
  CHECK(sim_read(&s, 1, 0, 0, 0x10, 4) == 0);
  CHECK(sim_read(&s, 0, 2, 0, 0x20, 2) == 0xDA00);
  CHECK((sim_read(&s, 1, 0, 0, 0x04, 2) & 2) == 0);                 /* memory decode stays off */
  CHECK(sim_read(&s, 4, 0, 0, 0x10, 4) == 0xD8000000);              /* the other card is still handled */
  CHECK(bar64(&s, 1, 0x14) == 0x800000000ULL);
}

static void t_small_rejected(void) {
  Sim s; UD3_STATE st; UD3_HW hw; UD3_ENV env = test_env();
  printf("root port refuses the memory window: small placement undone, 64-bit kept\n");
  machine(&s, 0x440000000ULL, 1, 0, 1); hw = hw_for(&s);
  mask(find(&s, 0, 2, 0), 0x20, 0, 2); mask(find(&s, 0, 2, 0), 0x22, 0, 2);
  CHECK(ud3_plan(&hw, &st, 0x440000000ULL, &env) == UD3_OK && ud3_apply(&hw, &st) == UD3_OK);
  CHECK(sim_read(&s, 1, 0, 0, 0x10, 4) == 0 && sim_read(&s, 1, 0, 0, 0x04, 2) == 0);
  CHECK((sim_read(&s, 1, 0, 0, 0x24, 4) & 0xFFFC) == 0);
  CHECK(bar64(&s, 1, 0x14) == 0x800000000ULL);
  CHECK(sim_read(&s, 4, 0, 0, 0x10, 4) == 0xD9000000);
}

static void t_quirk_bridge(void) {
  Sim s; UD3_STATE st; UD3_HW hw;
  printf("bridges need the bit-0 write (upstream quirk case)\n");
  machine(&s, 0x440000000ULL, 2, 0, 1); hw = hw_for(&s);
  CHECK(ud3_plan(&hw, &st, 0x440000000ULL, NULL) == UD3_OK);
  CHECK(ud3_apply(&hw, &st) == UD3_OK);
  CHECK((sim_read(&s, 0, 2, 0, 0x24, 2) & 1) == 1 && sim_read(&s, 0, 2, 0, 0x28, 4) == 0x8);
}

static void t_bridge_32bit_only(void) {
  Sim s; UD3_STATE st; UD3_HW hw;
  printf("bridges cannot do 64-bit: roll back, touch no chipset register\n");
  machine(&s, 0x440000000ULL, 0, 0, 1); hw = hw_for(&s);
  CHECK(ud3_plan(&hw, &st, 0x440000000ULL, NULL) == UD3_OK);
  CHECK(ud3_apply(&hw, &st) == UD3_E_BRIDGE);
  CHECK(bar64(&s, 1, 0x14) == 0 && bar64(&s, 1, 0x1C) == 0 && bar64(&s, 4, 0x14) == 0);
  CHECK(sim_read(&s, 0, 2, 0, 0x24, 2) == 0xFFF0 && sim_read(&s, 0, 2, 0, 0x26, 2) == 0x0000);
  CHECK(sim_read(&s, 0, 0x18, 1, 0x88, 4) == 0 && sim_read(&s, 0, 0, 0, 0x94, 4) == 0);
  CHECK(st.applied == 0 && ud3_refresh(&hw, &st) == UD3_NOTHING);
}

static void t_wrong_chipset(void) {
  Sim s; UD3_STATE st; UD3_HW hw;
  printf("non-AMD platform: bail before any MSR read or write\n");
  machine(&s, 0x440000000ULL, 1, 0, 0); hw = hw_for(&s);
  s.writes = 0;
  CHECK(ud3_plan(&hw, &st, 0x440000000ULL, NULL) == UD3_E_CHIPSET);
  CHECK(s.msr_reads == 0 && s.writes == 0);
  CHECK(ud3_apply(&hw, &st) == UD3_NOTHING);
}

static void t_slot1_used(void) {
  Sim s; UD3_STATE st; UD3_HW hw;
  printf("northbridge window 1 already in use: pick another slot\n");
  machine(&s, 0x440000000ULL, 1, 1, 1); hw = hw_for(&s);
  CHECK(ud3_plan(&hw, &st, 0x440000000ULL, NULL) == UD3_OK && st.nb_slot == 2);
  CHECK(ud3_apply(&hw, &st) == UD3_OK);
  CHECK(sim_read(&s, 0, 0x18, 1, 0x88, 4) == 0x00B00003);        /* existing window intact */
  CHECK(sim_read(&s, 0, 0x18, 1, 0x90, 4) == 0x08000003);
}

static void t_no_gpu(void) {
  Sim s; UD3_STATE st; UD3_HW hw;
  printf("supported chipset, GPUs already placed by firmware: nothing to do\n");
  machine(&s, 0x440000000ULL, 1, 0, 1); hw = hw_for(&s);
  sim_write(&s, 1, 0, 0, 0x18, 4, 0x8); sim_write(&s, 4, 0, 0, 0x18, 4, 0x10);
  sim_write(&s, 1, 0, 0, 0x1C, 4, 0x0); sim_write(&s, 1, 0, 0, 0x20, 4, 0xC);
  sim_write(&s, 4, 0, 0, 0x1C, 4, 0x0); sim_write(&s, 4, 0, 0, 0x20, 4, 0x14);
  s.writes = 0;
  CHECK(ud3_plan(&hw, &st, 0x440000000ULL, NULL) == UD3_NOTHING);
  CHECK(s.writes == 0);                                          /* fully placed machine: zero writes */
  CHECK(bar64(&s, 1, 0x14) == 0x800000000ULL);
}

static void t_too_much_ram(void) {
  Sim s; UD3_STATE st; UD3_HW hw;
  printf("no room under the ceiling: refuse\n");
  machine(&s, 0x3C00000000ULL, 1, 0, 1); hw = hw_for(&s);
  CHECK(ud3_plan(&hw, &st, 0x3C00000000ULL, NULL) == UD3_E_NOSPACE);
  CHECK(st.planned == 0 && ud3_apply(&hw, &st) == UD3_NOTHING);
}

static void t_dsdt(const char *path) {
  FILE *f; long n; uint8_t *t, *copy; UD3_HW hw; Sim s; unsigned sum = 0; long i;
  printf("DSDT patch on the real F4a table\n");
  memset(&s, 0, sizeof(s)); hw = hw_for(&s);
  f = fopen(path, "rb");
  if (!f) { printf("    SKIP: cannot open %s\n", path); return; }
  fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
  t = malloc((size_t)n); copy = malloc((size_t)n);
  if (fread(t, 1, (size_t)n, f) != (size_t)n) { printf("    FAIL: short read\n"); fails++; fclose(f); return; }
  fclose(f);
  memcpy(copy, t, (size_t)n);
  CHECK(ud3_patch_dsdt(&hw, t, (uint32_t)n, 0x800000000ULL, 0x1401FFFFFFULL) == UD3_OK);
  for (i = 0; i < n; i++) sum += t[i];
  CHECK((sum & 0xFF) == 0);
  { int diff = 0; for (i = 0; i < n; i++) if (t[i] != copy[i]) diff++; CHECK(diff > 0 && diff <= 25); }
  f = fopen("dsdt_patched.aml", "wb"); fwrite(t, 1, (size_t)n, f); fclose(f);
  /* a table without the variables must be left untouched */
  memcpy(t, copy, (size_t)n);
  for (i = 36; i + 5 < n; i++) if (!memcmp(t + i, "\x08MALH", 5)) t[i + 4] = 'X';
  memcpy(copy, t, (size_t)n);
  CHECK(ud3_patch_dsdt(&hw, t, (uint32_t)n, 0x800000000ULL, 0x1401FFFFFFULL) == UD3_E_VERIFY);
  CHECK(memcmp(t, copy, (size_t)n) == 0);
  free(t); free(copy);
}

int main(int argc, char **argv) {
  t_dual_16g();
  t_dual_32g();
  t_keep_subsystem();
  t_subsystem_all_ones();
  t_small_bars();
  t_small_after_onboard_bar();
  t_small_window_open();
  t_small_rejected();
  t_quirk_bridge();
  t_bridge_32bit_only();
  t_wrong_chipset();
  t_slot1_used();
  t_no_gpu();
  t_too_much_ram();
  if (argc > 1) t_dsdt(argv[1]);
  if (argc > 2) { Sim s; UD3_STATE st; UD3_HW hw; machine(&s, 0x440000000ULL, 1, 0, 1); hw = hw_for(&s);
                  { UD3_ENV e = test_env(); ud3_plan(&hw, &st, 0x440000000ULL, &e); } ud3_apply(&hw, &st); printf("---- sample log ----\n%s", s.log); }
  printf(fails ? "\n%d CHECK(S) FAILED\n" : "\nall checks passed\n", fails);
  return fails ? 1 : 0;
}
