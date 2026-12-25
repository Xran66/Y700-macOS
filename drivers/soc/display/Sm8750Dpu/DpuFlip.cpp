// SPDX-License-Identifier: BSD-2-Clause-Patent
// Sm8750Dpu B1b in the kernel (sm8750-dpu=2; docs/drivers/dpu.md sections 4.2, 6 and 8): DpuFlip.h's Hw (the MDSS/DPU block mapped
// once; the apps SMMU's page 0 and the DPU bank's page, stores only to that bank; the MDSS SPI 83 through ArmCpu with Sm8750Irq.h's
// storm guard; the table memory; the surfaces' wired pages; level 3's test pattern), the boot arguments,
// the ladder on the survey's thread, the watch while a surface is on the panel, and the "Sm8750DpuFlip" platform function.
//   sm8750-dpu-flip=N      1 (default): the boot framebuffer's addresses flushed again, 3 times; 2: + the boot framebuffer 64 rows
//                         lower for 2 s and back; 3: + the DPU's SMMU bank in place (identity + windows), a test pattern through
//                         window 0 for 2 s, the fault status after a minute, the bank back as found; 4: the bank in place and the
//                         flips served to NativeGopDisplay (native-gop-display-flip=1)
//   sm8750-dpu-flush=MASK  the CTL_FLUSH bits of a flip (default 0: the pipes' own bits)
//   sm8750-dpu-cadence=S   a "cadence N:" line every S s of flips: latched-flip intervals, the clean, the latch wait (default 0: off)
//   sm8750-dpu-watch=S     the fault/underrun check while a surface is on the panel (default 10, 0 off; nothing wakes while the boot
//                         framebuffer is)
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSString.h>
#include <kern/clock.h>
#include <kern/cpu_data.h>
#include <kern/thread.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include <vm/memory_types.h>
#include "DpuFlip.h"
#include "DpuFlipKernel.h"
#include "DpuDpOut.h"
#include <Sm8750DpuDpClient.h>
#include "Sm8750Irq.h"
#include <Sm8750SmmuLock.h>

extern "C" task_t kernel_task;
extern "C" volatile int32_t sm8750_dpu_stage;
extern "C" uint64_t gPhysBase, gPhysSize;
extern "C" vm_offset_t phystokv_range(uint64_t pa, vm_size_t *length);
extern "C" boolean_t pmap_valid_page(ppnum_t pn);
extern "C" unsigned pmap_cache_attributes(ppnum_t pn);

#if SM8750_DPU_IOSURFACE_CACHE_MODE
class IOSurface;
uint32_t ioSurfaceCacheMode(const IOSurface *) __asm("__ZNK9IOSurface12getCacheModeEv");
#endif

extern "C" boolean_t pmap_valid_address(uint64_t);
extern "C" int arm_aperture_contains_pa(unsigned long long);

namespace sm8750dpu {
extern volatile uint32_t gDpuActiveHz;
namespace smmu {
bool managedPage(uint64_t pa) { return pmap_valid_address(pa); }
uint64_t dramEnd() { return gPhysBase + gPhysSize; }
} // namespace smmu
namespace {

using sm8750irq::dsb;
using sm8750irq::rd32;
using sm8750irq::wr32;   // a store from a general register, never wzr (the trapped SMMU)

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  vlog(fmt, ap);
  va_end(ap);
}

void stage(int32_t value, const char *what)
{
  sm8750_dpu_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

// The CPU caches over [p, p + n) cleaned to the point of coherency by VA (DC CVAC: what the DPU and the SMMU's walker read is in
// memory; a read-permission operation, so a read-only alias takes it), then DSB.
void cleanRange(const void *p, size_t n)
{
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15), end = reinterpret_cast<uintptr_t>(p) + n;
  for (uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(line - 1); a < end; a += line) __asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
  dsb();
}

IOMemoryMap *mapIo(uint64_t pa, uint64_t bytes)
{
  IODeviceMemory *m = IODeviceMemory::withRange(pa, bytes);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  return map;
}

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

// A window owns the surface and wired backing.
struct Cookie {
  OSObject *surface;
  IOMemoryDescriptor *memory;
  bool prepared;
  unsigned references = 1;   // window, plus any in-flight readouts
};

bool aperturePage(uint64_t pa)
{
  // The allocator can supply pages outside the boot aperture after a server restart.
  // Use XNU's bank/hole map, also used by phystokv_range, rather than a contiguous envelope.
  return page_size == 4096 && !(pa & 4095) && arm_aperture_contains_pa(pa) &&
         pmap_valid_page(ppnum_t(pa >> 12));
}

// The 4 KiB pages of md (at most max); false with why when a segment is not 4 KiB aligned or there are too many.
bool listPages(IOMemoryDescriptor *md, uint64_t *pages, unsigned max, unsigned *count, const char **why)
{
  const uint64_t length = md->getLength();
  unsigned n = 0;
  for (uint64_t off = 0; off < length;) {
    const uint64_t remaining = length - off;
    IOByteCount seg = 0;
    const addr64_t pa = md->getPhysicalSegment(off, &seg, kIOMemoryMapperNone);
    if (!pa || !seg) {
      *why = "no physical segment";
      return false;
    }
    if ((pa & 0xfffu) || (seg < remaining && (seg & 0xfffu))) {
      *why = "a segment not 4 KiB aligned";
      return false;
    }
    const uint64_t span = seg < remaining ? seg : remaining;
    const uint64_t pageCount = 1 + (span - 1) / 4096;
    if (pageCount > max - n) {
      *why = "more pages than a window";
      return false;
    }
    const uint64_t lastPage = (pageCount - 1) * 4096;
    if (lastPage > UINT64_MAX - pa) {
      *why = "physical segment address overflow";
      return false;
    }
    for (uint64_t i = 0; i < pageCount; ++i) pages[n++] = pa + i * 4096;
    off += span;
  }
  *count = n;
  if (!n) *why = "empty";
  return n != 0;
}

// ------------------------------------------------------------------------------------------------------------- the Hw
IOSimpleLock *volatile gIntrLock = nullptr;
Sm8750DpuVsyncCallback gVsyncCallback = nullptr;
void *gVsyncContext = nullptr;
volatile uint64_t gVsyncTimeAbs = 0;
volatile uint64_t gVsyncSeq = 0;

IOSimpleLock *ensureIntrLock()
{
  IOSimpleLock *lock = __atomic_load_n(&gIntrLock, __ATOMIC_ACQUIRE);
  if (lock) return lock;
  IOSimpleLock *fresh = IOSimpleLockAlloc();
  if (!fresh) return nullptr;
  if (__atomic_compare_exchange_n(&gIntrLock, &lock, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fresh;
  IOSimpleLockFree(fresh);
  return lock;
}

class KernelHw {
 public:
  // The MDSS block (0xae00000) and the DPU behind it, one mapping: kMdss .. kMdp + kMdpBytes.
  uintptr_t mdss = 0;
  // The apps SMMU: page 0 (IDR0/IDR2) and the DPU bank's page (the only page ever stored to).
  uintptr_t smmu0 = 0, bank = 0;
  uint32_t bankOff = 0;
  uint64_t stores = 0, smmuStores = 0, refusedStores = 0;
  uint64_t readOnlyPrepares = 0;   // surfaces prepared kIODirectionOut because their own direction was refused
  // The vsync interrupt.
  sm8750irq::SpiLine line{};
  sm8750irq::Waiter waiter{};
  sm8750irq::MissGuard miss = sm8750irq::missGuard(3);
  volatile uint32_t sticky = 0;
  uint32_t seen = 0;
  bool attached = false;

  uint32_t rd(uint64_t pa)
  {
    if (!mdss || (pa & 3u) || pa < kMdss || pa > kMdp + kMdpBytes - 4) return 0xffffffffu;
    return rd32(mdss + uintptr_t(pa - kMdss));
  }
  void wr(uint64_t pa, uint32_t v)
  {
    if (!mdss || (pa & 3u) || ((pa < kMdp || pa > kMdp + kMdpBytes - 4) && !ubwc::isMdssWord(pa))) {   // nothing else outside the DPU
      ++refusedStores;
      return;
    }
    wr32(mdss + uintptr_t(pa - kMdss), v);
    ++stores;
  }
  void barrier() { dsb(); }
  uint32_t smmuRd(uint32_t off)
  {
    if (off & 3u) return 0xffffffffu;
    if (smmu0 && off < 0x1000) return rd32(smmu0 + off);
    if (bank && off >= bankOff && off - bankOff < 0x1000) return rd32(bank + (off - bankOff));
    return 0xffffffffu;
  }
  void smmuWr(uint32_t off, uint32_t v)
  {
    if (!bank || (off & 3u) || off < bankOff || off - bankOff >= 0x1000) {   // the route (SMR, S2CR, CBAR, CBA2R) and other banks: never
      ++refusedStores;
      return;
    }
    Sm8750AppsSmmuGuard guard(0x44505531u);
    if (!guard.held) { ++refusedStores; return; }
    wr32(bank + (off - bankOff), v);
    dsb();
    ++smmuStores;
  }
  uint64_t nowUs() { return sm8750dpu::nowUs(); }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }

  static void handler(void *context);
  template <class Fn>
  void withIntrLock(Fn &&fn)
  {
    IOSimpleLock *lock = ensureIntrLock();
    if (!lock) {
      fn();
      return;
    }
    const IOInterruptState state = IOSimpleLockLockDisableInterrupt(lock);
    fn();
    IOSimpleLockUnlockEnableInterrupt(lock, state);
  }
  uint64_t lastVsyncAbs() const { return __atomic_load_n(&gVsyncTimeAbs, __ATOMIC_ACQUIRE); }
  uint64_t lastVsyncSeq() const { return __atomic_load_n(&gVsyncSeq, __ATOMIC_ACQUIRE); }
  void attachIrq()
  {
    const uint32_t id = sm8750irq::intid(flip::kSpiMdss);
    const IOReturn r = line.attach(id, false, &KernelHw::handler, this);
    const uint32_t rb = line.readback;
    attached = r == kIOReturnSuccess;
    note("vsync: SPI %u (INTID %u, level) %s (%#x): readback %#x (group 1 %u, enabled %u, edge %u, priority %#x), router %#llx; %s",
         flip::kSpiMdss, id, attached ? "attached" : "NOT attached", r, rb, rb & 1, (rb >> 1) & 1, (rb >> 2) & 1, (rb >> 8) & 0xff,
         (unsigned long long)line.router, attached ? "INTF1's vsync wakes a latch wait, enabled only while a flush is pending"
                                                   : "CTL_FLUSH polled instead");
  }
  uint64_t deadCount = 0;   // the SPI's entries when it was declared lost: any entry since is a delivered interrupt again
  bool irqLive()
  {
    if (miss.dead && attached && line.live() && line.count() != deadCount) {
      miss.dead = false;
      miss.run = 0;
      note("vsync: SPI 83 delivers again (count %llu): interrupt-driven waits again", (unsigned long long)deadCount);
    }
    return attached && line.live() && !miss.dead;
  }
  void irqMiss()
  {
    if (miss.dead) return;
    if (miss.miss()) {
      deadCount = line.count();
      note("vsync: %u pending vsyncs in a row not delivered (SPI 83 count %llu, %llu strays): polled until it delivers again", miss.run,
           (unsigned long long)deadCount, (unsigned long long)line.strays);
    }
  }
  void irqDelivered() { miss.delivered(); }
  uint64_t irqCount() const { return attached ? line.count() : 0; }
  uint32_t takeIrqBits() { return __atomic_exchange_n(&sticky, 0u, __ATOMIC_ACQ_REL); }
  void vsyncArm() { seen = waiter.now(); }
  bool waitVsync(uint32_t us)
  {
    if (!irqLive()) {
      IOSleep(1);
      return false;
    }
    const uint32_t ms = (us + 999) / 1000;
    const bool woke = waiter.wait(seen, ms ? ms : 1);
    seen = waiter.now();
    return woke;
  }

  void clean(const void *p, size_t n) { cleanRange(p, n); }

  // The tables: one physically contiguous, cacheable buffer (cleaned after every write), kept for the boot.
  IOBufferMemoryDescriptor *tableMemory = nullptr, *guardMemory = nullptr;
  bool contiguous(IOBufferMemoryDescriptor *&bmd, uint64_t bytes, uint64_t *pa)
  {
    if (!bmd)
      bmd = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous) |
                                                                          IOOptionBits(kIOMemoryMapperNone), bytes, 16384);
    if (!bmd) return false;
    IOByteCount length = 0;
    *pa = bmd->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    return *pa && !(*pa & 0x3fffu) && length >= bytes && bmd->getBytesNoCopy();
  }
  bool allocTables(uint64_t **cpu, uint64_t *pa)
  {
    if (!contiguous(tableMemory, smmu::kTableBytes, pa)) return false;
    *cpu = static_cast<uint64_t *>(tableMemory->getBytesNoCopy());
    return true;
  }
  bool allocGuard(uint64_t *pa)
  {
    if (!contiguous(guardMemory, 16384, pa)) return false;
    bzero(guardMemory->getBytesNoCopy(), 16384);
    cleanRange(guardMemory->getBytesNoCopy(), 16384);
    return true;
  }

  uint64_t surfaceLength(const Sm8750DpuFlipRequest &r)
  {
    IOMemoryDescriptor *md = OSDynamicCast(IOMemoryDescriptor, static_cast<OSObject *>(r.memory));
    return md ? md->getLength() : 0;
  }
  bool surfaceMap(const Sm8750DpuFlipRequest &r, uint64_t *pages, unsigned max, unsigned *count, void **cookie, const char **why)
  {
    IOMemoryDescriptor *md = OSDynamicCast(IOMemoryDescriptor, static_cast<OSObject *>(r.memory));
    OSObject *surface = static_cast<OSObject *>(r.surface);
    if (!md || !surface) {
      *why = "not an IOMemoryDescriptor";
      return false;
    }
    // The memory's own direction, read-only only when that is refused (Sm8750DpuFlipClient.h, sm8750PrepareSurface): a first prepare of
    // kIODirectionOut would mark WindowServer's frame "prepared read only" while its window keeps it, and NativeGopDisplay's copy of
    // it could not be prepared any more (2026-11-15: black copies for the rest of the boot after the first flips).
    const Sm8750Prepared how = sm8750PrepareSurface(
        [md](bool readOnly) { return md->prepare(readOnly ? kIODirectionOut : kIODirectionNone) == kIOReturnSuccess; });
    if (how == sm8750PrepareNone) {
      *why = "prepare failed";
      return false;
    }
    if (how == sm8750PrepareReadOnly && readOnlyPrepares++ < 4)
      note("flip: a %llux%llu surface's memory could not be prepared with its own direction (prepared read-only elsewhere?): prepared "
           "read-only (%llu so far)", (unsigned long long)r.width, (unsigned long long)r.height, (unsigned long long)readOnlyPrepares);
    if (!listPages(md, pages, max, count, why)) {
      md->complete();
      return false;
    }
    Cookie *c = static_cast<Cookie *>(IOMallocZero(sizeof(Cookie)));
    if (!c) {
      md->complete();
      *why = "no memory";
      return false;
    }
    c->surface = surface;
    c->memory = md;
    c->prepared = true;
    c->references = 1;
    surface->retain();
    md->retain();
    *cookie = c;
    return true;
  }
  uint32_t surfaceCacheMode(void *cookie)
  {
#if SM8750_DPU_IOSURFACE_CACHE_MODE
    const Cookie *c = static_cast<Cookie *>(cookie);
    const auto *surface = c->surface->metaCast("IOSurface");
    return surface ? ioSurfaceCacheMode(reinterpret_cast<const IOSurface *>(surface)) : 0;
#else
    return 0;
#endif
  }
  flip::CleanPages surfaceAttributes(const uint64_t *pages, unsigned count)
  {
    return flip::cachePages(count, [&](unsigned i) { return pages[i] & smmu::kOutMask; },
                            [](uint64_t pa, unsigned &attr) {
                              if (!aperturePage(pa)) return false;
                              attr = pmap_cache_attributes(ppnum_t(pa >> 12));
                              return true;
                            }, VM_WIMG_MASK, VM_WIMG_WCOMB);
  }
  bool surfaceCleanPhysical(const uint64_t *ptes, uint64_t offset, uint64_t bytes)
  {
    if (offset > smmu::kSlotBytes || bytes > smmu::kSlotBytes - offset) return false;
    // Use the same wired pages the DPU sees. The DRAM aperture is used solely for maintenance.
    // Bound each contiguous run and finish its DSB on the issuing CPU.
    while (bytes) {
      const uint64_t index = offset >> 12, inPage = offset & 4095;
      const uint64_t page = ptes[index] & smmu::kOutMask;
      if (!aperturePage(page)) return false;
      vm_size_t run = bytes < 4096 - inPage ? bytes : 4096 - inPage;
      for (unsigned i = 1; i < 64 && run < bytes; ++i) {
        const uint64_t next = ptes[index + i] & smmu::kOutMask;
        if (next != page + uint64_t(i) * 4096 || !aperturePage(next)) break;
        run += bytes - run < 4096 ? bytes - run : 4096;
      }
      const vm_offset_t va = phystokv_range(page + inPage, &run);
      if (!va || !run || run > bytes || run > UINTPTR_MAX - va) return false;
      disable_preemption();
      cleanRange(reinterpret_cast<const void *>(va), run);
      enable_preemption();
      offset += run;
      bytes -= run;
    }
    return true;
  }
  void surfaceRelease(void *cookie)
  {
    Cookie *c = static_cast<Cookie *>(cookie);
    if (!c || __atomic_sub_fetch(&c->references, 1, __ATOMIC_ACQ_REL)) return;
    if (c->prepared) c->memory->complete();   // a complete's direction only carries its error/valid flags: none here
    c->memory->release();
    c->surface->release();
    IOFree(c, sizeof(Cookie));
  }

  // Level 3: 3200x2136 'BGRA' at row 12800, eight vertical bars (white yellow cyan green magenta red blue black, NativeGopDisplay's
  // native-gop-display-bars), a 16-pixel white border, a 256x256 black-and-white checker of 32-pixel squares at the top left inside it.
  bool testBuffer(uint64_t *pages, unsigned max, unsigned *count, void **cookie)
  {
    static const uint32_t bars[8] = {0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00, 0xffff00ff, 0xffff0000, 0xff0000ff, 0xff000000};
    const uint64_t bytes = uint64_t(kPanelHeight) * kSplashStride;
    IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, (bytes + 16383) & ~16383ull, 16384);
    if (!b) return false;
    uint32_t *px = static_cast<uint32_t *>(b->getBytesNoCopy());
    for (uint32_t y = 0; y < kPanelHeight; ++y)
      for (uint32_t x = 0; x < kPanelWidth; ++x) {
        uint32_t v = bars[x * 8 / kPanelWidth];
        if (x < 16 || y < 16 || x >= kPanelWidth - 16 || y >= kPanelHeight - 16) v = 0xffffffff;
        else if (x < 16 + 256 && y < 16 + 256) v = (((x - 16) / 32 + (y - 16) / 32) & 1) ? 0xff000000 : 0xffffffff;
        px[size_t(y) * kPanelWidth + x] = v;
      }
    cleanRange(px, size_t(bytes));
    const char *why = nullptr;
    if (b->prepare(kIODirectionOut) != kIOReturnSuccess) {
      b->release();
      return false;
    }
    Cookie *c = static_cast<Cookie *>(IOMallocZero(sizeof(Cookie)));
    if (!c || !listPages(b, pages, max, count, &why)) {
      if (why) note("flip 3: the test buffer: %s", why);
      if (c) IOFree(c, sizeof(Cookie));
      b->complete(kIODirectionOut);
      b->release();
      return false;
    }
    b->retain();   // as surface and as memory: two references, as surfaceRelease drops them
    *c = Cookie{b, b, true};
    *cookie = c;
    return true;
  }

  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    va_list ap;
    va_start(ap, fmt);
    vlog(fmt, ap);
    va_end(ap);
  }
};

constinit KernelHw gHw;
constinit flip::Flipper<KernelHw> gFlipper(gHw);
IOLock *volatile gLock;
const OSSymbol *volatile gSymbol;
const OSSymbol *volatile gVsyncSymbol;
volatile bool gServing;            // step 4 ready: requests go to the engine (else refused without the lock)
volatile bool gPanelPaused;        // under gLock: no flips or watch while timing is stopped
sm8750irq::Waiter gWatch;           // the watch thread's wake-up: a surface came on the panel
IOService *gOwner;

void KernelHw::handler(void *context)
{
  const uint64_t irqTs = mach_absolute_time();
  KernelHw *h = static_cast<KernelHw *>(context);
  const uint32_t bits = flip::serviceIrq([h](uint64_t pa) { return h->rd(pa); },
                                         [h](uint64_t pa, uint32_t v) { wr32(h->mdss + uintptr_t(pa - kMdss), v); });
  dsb();
  if (bits) {
    __atomic_fetch_or(&h->sticky, bits, __ATOMIC_RELEASE);
    if (bits & flip::kVsyncIntf1) {
      IOSimpleLock *lock = __atomic_load_n(&gIntrLock, __ATOMIC_ACQUIRE);
      if (lock) IOSimpleLockLock(lock);
      const uint64_t seq = gVsyncSeq + 1;
      gVsyncSeq = seq;
      gVsyncTimeAbs = irqTs;
      if (gFlipper.vblank.onVsyncIrq()) {
        gFlipper.intrEn &= ~flip::kVsyncIntf1;
        wr32(h->mdss + uintptr_t(kMdp + kTopIntrEn - kMdss), gFlipper.intrEn);
        dsb();
      }
      Sm8750DpuVsyncCallback cb = gVsyncCallback;
      void *ctx = gVsyncContext;
      if (cb) cb(ctx, irqTs, seq);
      if (lock) IOSimpleLockUnlock(lock);
    }
    h->waiter.kick();
    return;
  }
  if (h->line.stray()) h->waiter.kick();   // a storm: the line is off at the GIC now, the waits poll
}

// The boot loader's table memory for the walk of a bank it translates (sm8750-dpu-smmu=3): pages mapped on demand, read only.
struct TablePage {
  uint64_t pa;
  IOMemoryMap *map;
};
TablePage gTablePages[16];
unsigned gTablePageCount;
uint64_t tableLoad64(uint64_t pa)
{
  if (pa & 7u) return 0;
  const uint64_t base = pa & ~0xfffull;
  uintptr_t va = 0;
  for (unsigned i = 0; i < gTablePageCount && !va; ++i)
    if (gTablePages[i].pa == base) va = uintptr_t(gTablePages[i].map->getVirtualAddress());
  if (!va && gTablePageCount < 16) {
    IOMemoryMap *map = mapIo(base, 0x1000);
    if (map) {
      gTablePages[gTablePageCount++] = {base, map};
      va = uintptr_t(map->getVirtualAddress());
    }
  }
  if (!va) return 0;
  return uint64_t(rd32(va + uintptr_t(pa & 0xfff))) | uint64_t(rd32(va + uintptr_t(pa & 0xfff) + 4)) << 32;
}

void publish(const char *what)
{
  if (!gOwner) return;
  OSString *s = OSString::withCString(what);
  if (s) {
    gOwner->setProperty("sm8750-dpu-b1b", s);
    s->release();
  }
}

}  // namespace

IOReturn scanoutRead(Sm8750DpuScanoutRequest *request)
{
  if (!request || !request->read) return kIOReturnBadArgument;
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (!lock) return kIOReturnNotFound;   // no flip engine
  IOLockLock(lock);

  const auto target = gFlipper.current;
  const int shown = gFlipper.slots.shown;
  Cookie *cookie = nullptr;
  uint64_t offset = 0;
  if (target.surface && gFlipper.state == flip::State::ready && unsigned(shown) < smmu::kSlots)
    cookie = static_cast<Cookie *>(gFlipper.slots.slot[shown].cookie);
  if (cookie) {
    offset = target.flagsStride ? target.flags - smmu::slotIova(unsigned(shown))
                                : (target.base - smmu::slotIova(unsigned(shown))) + uint64_t(target.sourceY) * target.stride + uint64_t(target.sourceX) * 4;
    __atomic_add_fetch(&cookie->references, 1, __ATOMIC_RELAXED);
  }
  const bool boot = flip::sameTarget(target, flip::Target{}) && gFlipper.slots.pending < 0;
  IOLockUnlock(lock);
  if (!cookie && !boot) return kIOReturnNotReadable;

  IOMemoryMap *map = cookie ? cookie->memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly) : nullptr;
  IOMemoryMap *temporary = map;
  request->error = request->read(request->context, cookie ? cookie->surface : nullptr, map, offset, target.stride,
                                 cookie ? target.sourceWidth : 0, cookie ? target.sourceHeight : 0, target.flagsStride ? target.base - target.flags : 0);
  if (temporary) temporary->release();
  gHw.surfaceRelease(cookie);
  return kIOReturnSuccess;
}

// The flip and slice workers share CTL_FLUSH. Hold this lock from staging through the latch.
IOLock *flipTransactionLock()
{
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (lock) return lock;
  IOLock *fresh = IOLockAlloc();
  if (!fresh) return nullptr;
  if (__atomic_compare_exchange_n(&gLock, &lock, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fresh;
  IOLockFree(fresh);
  return lock;
}

void flipInvalidateCleanEpochs()
{
  gFlipper.invalidateCleanEpochs();
}

uint32_t flipPendingUnderruns(bool clear)
{
  const uint32_t bits = clear ? __atomic_fetch_and(&gHw.sticky, ~flip::kUnderrunBits, __ATOMIC_ACQ_REL)
                              : __atomic_load_n(&gHw.sticky, __ATOMIC_ACQUIRE);
  return bits & flip::kUnderrunBits;
}

void flipPanelBegin()
{
  if (IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) {
    IOLockLock(lock);
    __atomic_store_n(&gPanelPaused, true, __ATOMIC_RELEASE);   // drain the current flip, then reject new ones while the panel worker runs
    gHw.withIntrLock([] {
      if (gFlipper.vblank.disable() && gHw.mdss && gFlipper.state == flip::State::ready) {
        gFlipper.intrEn &= ~flip::kVsyncIntf1;
        wr32(gHw.mdss + uintptr_t(kMdp + kTopIntrEn - kMdss), gFlipper.intrEn);
        dsb();
      }
    });
    IOLockUnlock(lock);
  }
}

void flipPanelEnd(bool paused)
{
  if (IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) {
    IOLockLock(lock);
    __atomic_store_n(&gPanelPaused, paused, __ATOMIC_RELEASE);
    if (!paused) gFlipper.invalidateCleanEpochs();
    IOLockUnlock(lock);
    gWatch.kick();
  }
}

bool flipFunction(const OSSymbol *name, void *request, void *handoff, IOReturn *result)
{
  const OSSymbol *ours = __atomic_load_n(&gSymbol, __ATOMIC_ACQUIRE);
  if (!name || !ours || !name->isEqualTo(ours)) return false;
  Sm8750DpuFlipRequest *r = static_cast<Sm8750DpuFlipRequest *>(request);
  *result = kIOReturnSuccess;
  if (!r || r->size < sizeof(Sm8750DpuFlipRequest) || r->version != kSm8750DpuFlipVersion) {
    if (r && sm8750DpuFlipResultFits(r->size)) r->result = kSm8750DpuFlipVersionMismatch;
    *result = kIOReturnBadArgument;
    return true;
  }
  if (!__atomic_load_n(&gServing, __ATOMIC_ACQUIRE)) {   // not serving: nothing on the panel but the boot framebuffer
    r->result = (r->surface || r->keepBase) ? kSm8750DpuFlipOff : kSm8750DpuFlipShown;
    r->latchUs = r->workUs = 0;
    r->latched = 0;
    r->latchTimeAbs = r->latchSeq = 0;
    return true;
  }
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  IOLockLock(lock);
  if (__atomic_load_n(&gPanelPaused, __ATOMIC_ACQUIRE)) {
    r->result = kSm8750DpuFlipPaused;
    r->latchUs = r->workUs = 0;
    r->latched = 0;
    r->latchTimeAbs = r->latchSeq = 0;
    IOLockUnlock(lock);
    return true;
  }
  const bool before = gFlipper.watching();
  gFlipper.request(*r, reinterpret_cast<uintptr_t>(handoff) == kSm8750DpuFlipProducerComplete);
  const bool after = gFlipper.watching();
  IOLockUnlock(lock);
  if (after && !before) gWatch.kick();
  return true;
}

bool vsyncFunction(const OSSymbol *name, void *request, IOReturn *result)
{
  if (!name) return false;
  const OSSymbol *ours = __atomic_load_n(&gVsyncSymbol, __ATOMIC_ACQUIRE);
  if (ours ? !name->isEqualTo(ours) : !name->isEqualTo(kSm8750DpuVsyncFunction)) return false;
  Sm8750DpuVsyncRequest *r = static_cast<Sm8750DpuVsyncRequest *>(request);
  if (!r || r->size < sizeof(Sm8750DpuVsyncRequest) || r->version != kSm8750DpuVsyncVersion) {
    *result = kIOReturnBadArgument;
    return true;
  }
  if (!ensureIntrLock()) {
    *result = kIOReturnNoMemory;
    return true;
  }
  *result = kIOReturnSuccess;
  gHw.withIntrLock([&] {
    const bool serving = __atomic_load_n(&gServing, __ATOMIC_ACQUIRE);
    const bool paused = __atomic_load_n(&gPanelPaused, __ATOMIC_ACQUIRE);
    const bool live = serving && !paused && gHw.irqLive();
    switch (r->op) {
      case kSm8750DpuVsyncRegister:
        gVsyncCallback = r->callback;
        gVsyncContext = r->context;
        if (!r->callback) {
          gFlipper.vblankKeepFrames = 0;
          gFlipper.vblank.idleLeft = 0;
          if (!gFlipper.vblank.flipBusy && gFlipper.vblank.enabled && gHw.mdss && gFlipper.state == flip::State::ready) {
            gFlipper.vblank.enabled = false;
            gFlipper.intrEn &= ~flip::kVsyncIntf1;
            wr32(gHw.mdss + uintptr_t(kMdp + kTopIntrEn - kMdss), gFlipper.intrEn);
            dsb();
          }
        }
        break;
      case kSm8750DpuVsyncActivity: {
        const uint32_t curHz = __atomic_load_n(&::sm8750dpu::gDpuActiveHz, __ATOMIC_RELAXED);
        const uint32_t frames = r->idleFrames ? r->idleFrames : kSm8750DpuVsyncOffDelayMs * (curHz ? curHz : kModes[0].hz) / 1000;
        gFlipper.vblankKeepFrames = frames;
        if (live && gFlipper.vblank.activity(frames)) {
          wr32(gHw.mdss + uintptr_t(kMdp + flip::kTopIntrClear - kMdss), flip::kVsyncIntf1);
          gFlipper.intrEn |= flip::kVsyncIntf1;
          wr32(gHw.mdss + uintptr_t(kMdp + kTopIntrEn - kMdss), gFlipper.intrEn);
          dsb();
        }
        break;
      }
      case kSm8750DpuVsyncDisable:
        gFlipper.vblankKeepFrames = 0;
        gFlipper.vblank.idleLeft = 0;
        if (!gFlipper.vblank.flipBusy && gFlipper.vblank.enabled && gHw.mdss && gFlipper.state == flip::State::ready) {
          gFlipper.vblank.enabled = false;
          gFlipper.intrEn &= ~flip::kVsyncIntf1;
          wr32(gHw.mdss + uintptr_t(kMdp + kTopIntrEn - kMdss), gFlipper.intrEn);
          dsb();
        }
        break;
      case kSm8750DpuVsyncQuery:
        break;
      default:
        *result = kIOReturnBadArgument;
        return;
    }
    r->timestampAbs = gVsyncTimeAbs;
    r->seq = gVsyncSeq;
    r->irqLive = live ? 1u : 0u;
    r->active = gFlipper.vblank.enabled ? 1u : 0u;
    r->activeHzPtr = &::sm8750dpu::gDpuActiveHz;
  });
  return true;
}

namespace {

int cleanSkipSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  IOLockLock(lock);
  int value = !gFlipper.cfg.forceFullClean;
  IOLockUnlock(lock);
  const int err = sysctl_handle_int(oid, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 0 && value != 1) return EINVAL;
  IOLockLock(lock);
  gFlipper.cfg.forceFullClean = !value;
  ++gFlipper.st.cleanPolicyWrites;
  // Restart epoch qualification even for a slot that is idle during the control.
  flipInvalidateCleanEpochs();
  IOLockUnlock(lock);
  return 0;
}

// What the registry shows of the flipper, copied under the flip lock.
struct WatchState {
  flip::Stats st;
  uint64_t refusedStores;
  bool cursorReady;
};
WatchState watchState() { return {gFlipper.st, gHw.refusedStores, gFlipper.cursorReady}; }
void publishWatchProperties(const WatchState &w)
{
  if (!gOwner) return;
  gOwner->setProperty("sm8750-dpu-latch-timeouts", w.st.latchTimeouts, 64);
  gOwner->setProperty("sm8750-dpu-late-latches", w.st.lateLatches, 64);
  gOwner->setProperty("sm8750-dpu-underruns", w.st.underruns, 64);
  gOwner->setProperty("sm8750-dpu-smmu-faults", w.st.smmuFaults, 64);
  gOwner->setProperty("sm8750-dpu-refused-stores", w.refusedStores, 64);
  gOwner->setProperty("sm8750-dpu-cursor-ready", w.cursorReady);
  gOwner->setProperty("sm8750-dpu-cursor-flips", w.st.cursorFlips, 64);
  gOwner->setProperty("sm8750-dpu-cursor-only-flips", w.st.cursorOnlyFlips, 64);
  gOwner->setProperty("sm8750-dpu-cursor-maps", w.st.cursorMaps, 64);
  gOwner->setProperty("sm8750-dpu-flips", w.st.flips, 64);
  gOwner->setProperty("sm8750-dpu-compressed-flips", w.st.compressedFlips, 64);
  gOwner->setProperty("sm8750-dpu-decode-errors", w.st.decodeErrors, 64);
}

int misrSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  IOLock *lock = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
  if (!lock) return ENODEV;
  IOLockLock(lock);
  if (!gHw.mdss || __atomic_load_n(&gPanelPaused, __ATOMIC_ACQUIRE)) {
    IOLockUnlock(lock);
    return EAGAIN;
  }
  const uint64_t t0 = nowUs();
  for (unsigned m = 0; m < 4; ++m)
    gHw.wr(kMdp + kLmBase + kLmStride * m + kLmMisrCtrl, kMisrStatusClear);
  gHw.barrier();
  for (unsigned m = 0; m < 4; ++m)
    gHw.wr(kMdp + kLmBase + kLmStride * m + kLmMisrCtrl, kMisrFrameCount | kMisrEnable | kMisrFreeRun);
  gHw.barrier();
  bool done = false;
  uint32_t ctrl[4] = {}, sig[4] = {};
  IOSleep(12);
  for (unsigned tries = 0; tries < 30; ++tries) {
    done = true;
    for (unsigned m = 0; m < 4; ++m) {
      ctrl[m] = gHw.rd(kMdp + kLmBase + kLmStride * m + kLmMisrCtrl);
      if (!(ctrl[m] & kMisrStatus)) done = false;
    }
    if (done) break;
    IOSleep(2);
  }
  for (unsigned m = 0; m < 4; ++m) {
    sig[m] = gHw.rd(kMdp + kLmBase + kLmStride * m + kLmMisrSig);
    gHw.wr(kMdp + kLmBase + kLmStride * m + kLmMisrCtrl, 0);
  }
  gHw.barrier();
  const uint32_t ms = uint32_t((nowUs() - t0) / 1000);
  const WatchState watched = watchState();
  IOLockUnlock(lock);
  publishWatchProperties(watched);
  char out[192];
  snprintf(out, sizeof out,
           "ok=%u lm0=%08x lm1=%08x lm2=%08x lm3=%08x ctrl=%08x,%08x,%08x,%08x ms=%u",
           unsigned(done), sig[0], sig[1], sig[2], sig[3], ctrl[0], ctrl[1], ctrl[2], ctrl[3], ms);
  return SYSCTL_OUT(req, out, strlen(out) + 1);
}

void registerCleanSkipSysctl()
{
  static struct sysctl_oid oid;
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oid.oid_name = "sm8750_dpu_clean_skip";
  oid.oid_handler = cleanSkipSysctl;
  oid.oid_fmt = "I";
  oid.oid_descr = "Sm8750Dpu WC-clean policy (0 full clean, 1 conditional)";
  oid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oid);

  static struct sysctl_oid oidMisr;
  oidMisr.oid_parent = &sysctl__machdep_children;
  oidMisr.oid_number = OID_AUTO;
  oidMisr.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oidMisr.oid_name = "sm8750_dpu_misr";
  oidMisr.oid_handler = misrSysctl;
  oidMisr.oid_fmt = "A";
  oidMisr.oid_descr = "Sm8750Dpu LM0..LM3 hardware pixel MISR signatures";
  oidMisr.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oidMisr);
}

}  // namespace


// ------------------------------------------------------------------------------------------------ DP-out (CTL1+LM4+DMA0+INTF0)
namespace {

struct DpOutState {
  IOBufferMemoryDescriptor *l3Mem = nullptr;
  uint64_t *l3Cpu = nullptr;
  uint64_t l3Pa = 0;
  bool l3Attached = false;

  IOBufferMemoryDescriptor *barsBuf = nullptr;
  IOMemoryMap *barsMap = nullptr;
  uint64_t *pagesScratch = nullptr; // kDpSlotPages entries

  struct SurfSlot {
    const void *surface = nullptr;
    const void *memory = nullptr;
    void *cookie = nullptr;
    uint64_t used = 0;
    uint32_t iova = 0;
  };
  SurfSlot surfSlots[dpout::kDpSlots]{};
  uint64_t surfClock = 0;
  int shownSlot = 0;
  bool isUbwc = false;
  uint64_t dpFlips = 0, dpUbwcFlips = 0, dpUbwcErrs = 0;
  uint32_t slot0Iova = 0, slot0Stride = 0;

  bool hwOn = false;
  uint32_t width = 0, height = 0;
  uint32_t activeIova = 0, activeStride = 0;
  uint32_t slotMappedMask = 0;
  uint32_t savedIntfMux = 0x0f0f0f0fu;
  bool savedIntfMuxValid = false;
};

DpOutState gDpOut;
IOLock *volatile gDpLock = nullptr;

IOLock *ensureDpLock()
{
  IOLock *l = __atomic_load_n(&gDpLock, __ATOMIC_ACQUIRE);
  if (l) return l;
  IOLock *fresh = IOLockAlloc();
  if (!fresh) return nullptr;
  if (__atomic_compare_exchange_n(&gDpLock, &l, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return fresh;
  IOLockFree(fresh);
  return l;
}

void dpPublishInfo(uint32_t lastUbwcErr)
{
  if (!gOwner) return;
  char buf[192];
  snprintf(buf, sizeof buf, "hwOn=%u flips=%llu ubwc=%llu errs=%llu lastUbwcErr=0x%08x slot=%d iova=0x%08x fsr=0x%08x",
           gDpOut.hwOn ? 1u : 0u, (unsigned long long)gDpOut.dpFlips, (unsigned long long)gDpOut.dpUbwcFlips,
           (unsigned long long)gDpOut.dpUbwcErrs, lastUbwcErr, gDpOut.shownSlot, gDpOut.activeIova,
           gFlipper.smmuOn ? gHw.smmuRd(gFlipper.plan.cb + smmu::kFsr) : 0u);
  if (OSString *os = OSString::withCString(buf)) {
    gOwner->setProperty("sm8750-dpu-dpout-info", os);
    os->release();
  }
}

struct DpMainLockGuard {
  IOLock *l;
  explicit DpMainLockGuard() : l(__atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) { if (l) IOLockLock(l); }
  ~DpMainLockGuard() { if (l) IOLockUnlock(l); }
};

struct DpSmmuIo {
  uint32_t rd(uint32_t off) { return gHw.smmuRd(off); }
  void wr(uint32_t off, uint32_t v) { gHw.smmuWr(off, v); }
  void delayUs(uint32_t us) { gHw.delayUs(us); }
};

void dpSetWhy(Sm8750DpuDpOutRequest &r, const char *msg)
{
  if (!msg) msg = "";
  strlcpy(r.why, msg, sizeof r.why);
}

void dpFillStatus(Sm8750DpuDpOutRequest &r)
{
  r.hwOn = gDpOut.hwOn ? 1u : 0u;
  r.maxWidth = dpout::kDpMaxWidth;
  if (gHw.mdss) {
    r.frameCount = gHw.rd(dpout::kIntfPa + kIntfFrameCount);
    r.flushPending = gHw.rd(dpout::kCtlPa + kCtlFlush);
    r.topIntr = gHw.rd(kMdp + kTopIntrStatus);
    r.dpPhySel = gHw.rd(kMdp + kTopDpPhyIntfSel);
  }
  if (gFlipper.smmuOn) {
    r.smmuFsr = gHw.smmuRd(gFlipper.plan.cb + smmu::kFsr);
  }
}

bool dpEnsureTablesLocked(const char **why)
{
  DpMainLockGuard mg;
  if (!gFlipper.smmuOn || !gFlipper.tables.cpu || !gFlipper.guardPa) {
    *why = "smmu not live";
    return false;
  }
  if (!gDpOut.pagesScratch) {
    gDpOut.pagesScratch = static_cast<uint64_t *>(IOMallocZero(size_t(dpout::kDpSlotPages) * sizeof(uint64_t)));
    if (!gDpOut.pagesScratch) {
      *why = "no pagesScratch";
      return false;
    }
  }
  if (gDpOut.l3Attached) return true;

  constexpr uint64_t kDpL3Pages = uint64_t(dpout::kDpSlots) * dpout::kDpL3PerSlot; // 64 pages = 256 KiB
  constexpr uint64_t kDpL3Bytes = kDpL3Pages * 4096ull;
  if (!gHw.contiguous(gDpOut.l3Mem, kDpL3Bytes, &gDpOut.l3Pa)) {
    *why = "alloc dp l3 failed";
    return false;
  }
  gDpOut.l3Cpu = static_cast<uint64_t *>(gDpOut.l3Mem->getBytesNoCopy());
  bzero(gDpOut.l3Cpu, size_t(kDpL3Bytes));
  gHw.clean(gDpOut.l3Cpu, size_t(kDpL3Bytes));

  uint64_t *l2 = gFlipper.tables.page(smmu::kL2Page);
  const unsigned baseIdx = dpout::kDpWindowBase >> 21;
  for (unsigned k = 0; k < kDpL3Pages; ++k) {
    l2[baseIdx + k] = smmu::tableDesc(gDpOut.l3Pa + 4096ull * k);
  }
  gHw.clean(l2 + baseIdx, size_t(kDpL3Pages) * sizeof(uint64_t));
  DpSmmuIo sio;
  if (!smmu::tlbSync(sio, gFlipper.plan.cb)) {
    *why = "tlbSync l2 attach failed";
    return false;
  }
  gDpOut.l3Attached = true;
  note("dpout: attached %llu L3 pages at IOVA 0x%08x..0x%08x (pa %#llx)",
       (unsigned long long)kDpL3Pages, dpout::kDpWindowBase,
       dpout::dpSlotIova(dpout::kDpSlots) - 1u, (unsigned long long)gDpOut.l3Pa);
  return true;
}

bool dpMapSlotLocked(unsigned slot, const uint64_t *pages, unsigned count, uint32_t *iovaOut, const char **why)
{
  if (slot >= dpout::kDpSlots) {
    *why = "bad dp slot";
    return false;
  }
  if (!dpEnsureTablesLocked(why)) return false;
  DpMainLockGuard mg;
  if (!pages || !count || count > dpout::kDpSlotPages - dpout::kDpGuardPages) {
    *why = "bad dp page count";
    return false;
  }
  for (unsigned i = 0; i < count; ++i) {
    if ((pages[i] & 0xfffu) || !smmu::managedPage(pages[i])) {
      *why = "dp page outside ram or unaligned";
      return false;
    }
  }
  uint64_t *l3 = gDpOut.l3Cpu + size_t(slot) * dpout::kDpSlotPages;
  const smmu::Stage st = gFlipper.tables.stage;
  for (unsigned i = 0; i < dpout::kDpSlotPages; ++i) {
    if (i < count) {
      l3[i] = smmu::pageDesc(st, pages[i], false);
    } else if (i < count + dpout::kDpGuardPages) {
      l3[i] = smmu::pageDesc(st, gFlipper.guardPa + 4096ull * (i - count), false);
    } else {
      l3[i] = 0;
    }
  }
  gHw.clean(l3, size_t(dpout::kDpSlotPages) * sizeof(uint64_t));
  DpSmmuIo sio;
  if (!smmu::tlbSync(sio, gFlipper.plan.cb)) {
    *why = "tlbSync mapSlot failed";
    return false;
  }
  gDpOut.slotMappedMask |= (1u << slot);
  if (iovaOut) *iovaOut = dpout::dpSlotIova(slot);
  return true;
}

void dpUnmapSlotLocked(unsigned slot)
{
  DpMainLockGuard mg;
  if (!gDpOut.l3Attached || slot >= dpout::kDpSlots) return;
  if (!(gDpOut.slotMappedMask & (1u << slot))) return;
  uint64_t *l3 = gDpOut.l3Cpu + size_t(slot) * dpout::kDpSlotPages;
  bzero(l3, size_t(dpout::kDpSlotPages) * sizeof(uint64_t));
  gHw.clean(l3, size_t(dpout::kDpSlotPages) * sizeof(uint64_t));
  DpSmmuIo sio;
  (void)smmu::tlbSync(sio, gFlipper.plan.cb);
  gDpOut.slotMappedMask &= ~(1u << slot);
}

void dpFreeBarsLocked()
{
  if (gDpOut.barsMap) {
    gDpOut.barsMap->release();
    gDpOut.barsMap = nullptr;
  }
  if (gDpOut.barsBuf) {
    gDpOut.barsBuf->release();
    gDpOut.barsBuf = nullptr;
  }
}

void dpStopLocked()
{
  if (gDpOut.hwOn && gHw.mdss) {
    const uint32_t f0 = gHw.rd(dpout::kIntfPa + kIntfFrameCount);
    gHw.wr(dpout::kIntfPa + kIntfEn, 0u);
    gHw.barrier();
    for (unsigned i = 0; i < 45; ++i) {
      if (gHw.rd(dpout::kIntfPa + kIntfFrameCount) != f0) break;
      IODelay(1000);
    }
    IODelay(3000); // drain any final DMA0 AXI bursts

    // Clear CTL1 active masks & LM4 stage 0
    gHw.wr(dpout::kCtlPa + kCtlFetchActive, 0u);
    gHw.wr(dpout::kCtlPa + kCtlPipeActive, 0u);
    gHw.wr(dpout::kCtlPa + kCtlLayerActive, 0u);
    gHw.wr(dpout::kCtlPa + kCtlIntfActive, 0u);
    gHw.wr(dpout::kCtlPa + kCtlMerge3dActive, 0u);
    gHw.wr(dpout::kCtlPa + kCtlDscActive, 0u);
    gHw.wr(dpout::kCtlPa + kCtlTop, 0u);
    const uint64_t st0 = dpout::kLmPa + lmStage(0u);
    gHw.wr(st0 + kLmFgSrcSel, dpout::kLmNoSource);
    gHw.wr(st0 + kLmBlendOp, 0u);
    gHw.wr(st0 + kLmConstAlpha, 0u);
    gHw.wr(dpout::kLmPa + kLmOutSize, 0u);
    gHw.wr(dpout::kIntfPa + kIntfCountEn, 0u);
    if (gDpOut.savedIntfMuxValid) {
      gHw.wr(dpout::kIntfPa + kIntfMux, gDpOut.savedIntfMux);
    } else {
      gHw.wr(dpout::kIntfPa + kIntfMux, (gHw.rd(dpout::kIntfPa + kIntfMux) & ~0xfu) | 0xfu);
    }
    gHw.barrier();
    IODelay(2000);
    gDpOut.hwOn = false;
    gDpOut.width = gDpOut.height = 0;
    gDpOut.activeIova = gDpOut.activeStride = 0;
  }
  for (unsigned s = 0; s < dpout::kDpSlots; ++s) dpUnmapSlotLocked(s);
  for (unsigned s = 1; s < dpout::kDpSlots; ++s) {
    if (gDpOut.surfSlots[s].cookie) {
      gHw.surfaceRelease(gDpOut.surfSlots[s].cookie);
      gDpOut.surfSlots[s] = {};
    }
  }
  gDpOut.shownSlot = 0;
  gDpOut.isUbwc = false;
  dpFreeBarsLocked();
  dpPublishInfo(0u);
  note("dpout: stopped (smmuFsr=0x%08x)", gFlipper.smmuOn ? gHw.smmuRd(gFlipper.plan.cb + smmu::kFsr) : 0u);
}

bool dpStartPipeLocked(const Sm8750DpuDpTiming &tm, uint32_t iova, uint32_t stride,
                       uint16_t srcX, uint16_t srcY, uint16_t srcW, uint16_t srcH,
                       uint16_t dstX, uint16_t dstY, uint16_t dstW, uint16_t dstH,
                       const char **why)
{
  if (!gHw.mdss || !gFlipper.smmuOn) {
    *why = "dpu/smmu not ready";
    return false;
  }
  const uint32_t w = tm.hdisplay;
  const uint32_t h = tm.vdisplay;
  if (!w || !h || w > dpout::kDpMaxWidth || h > 2160u || !iova || stride < w * 4u) {
    *why = "invalid dp timing/surface";
    return false;
  }
  if (!srcW) srcW = uint16_t(w);
  if (!srcH) srcH = uint16_t(h);
  if (!dstW) dstW = uint16_t(w);
  if (!dstH) dstH = uint16_t(h);
  if (srcW != dstW || srcH != dstH || uint32_t(dstX) + dstW > w || uint32_t(dstY) + dstH > h) {
    *why = "dma0 does not scale or out of bounds";
    return false;
  }

  // Guard against touching any active internal block (CTL1/LM4/DMA0/INTF0 must be idle before start)
  const uint32_t ctl0Intf = gHw.rd(kMdp + kCtlBase + kCtlIntfActive);
  if (ctl0Intf & 1u) {
    *why = "ctl0 owns intf0";
    return false;
  }
  const uint32_t ctl0Pipes = gHw.rd(kMdp + kCtlBase + kCtlFetchActive) | gHw.rd(kMdp + kCtlBase + kCtlPipeActive);
  if (ctl0Pipes & dpout::kPipeActiveBit) {
    *why = "ctl0 owns dma0";
    return false;
  }
  const uint32_t ctl0Lms = gHw.rd(kMdp + kCtlBase + kCtlLayerActive);
  if (ctl0Lms & (1u << dpout::kLmIdx)) {
    *why = "ctl0 owns lm4";
    return false;
  }

  const dpout::IntfTimingRegs t = dpout::computeIntfTiming(tm);
  const uint32_t lmSize  = (h << 16) | w;
  const uint32_t srcSize = (uint32_t(srcH) << 16) | srcW;
  const uint32_t srcXy   = (uint32_t(srcY) << 16) | srcX;
  const uint32_t outSize = (uint32_t(dstH) << 16) | dstW;
  const uint32_t outXy   = (uint32_t(dstY) << 16) | dstX;

  // 1. SSPP DMA0 (DPU 12.0: direct offsets from 0x24000, QoS from verified cursorDefaults)
  const cursor::PipeDefaults &defs = gFlipper.cursorDefaults;
  const uint64_t pipe = dpout::kPipePa;
  gHw.wr(pipe + kSrc1Addr, 0u);
  gHw.wr(pipe + kSrc2Addr, 0u);
  gHw.wr(pipe + kSrc3Addr, 0u);
  gHw.wr(pipe + kYStride1, 0u);
  gHw.wr(pipe + kMultirect, 0u);
  gHw.wr(pipe + kConstColor, 0u);
  gHw.wr(pipe + kFetchConfig, defs.fetchConfig);
  gHw.wr(pipe + kDangerLut, defs.dangerLut);
  gHw.wr(pipe + kSafeLut, defs.safeLut);
  gHw.wr(pipe + kCreqLut0, defs.creqLut0);
  gHw.wr(pipe + kCreqLut1, defs.creqLut1);
  gHw.wr(pipe + kCdpCntl, defs.cdpCntl);
  gHw.wr(pipe + kQosCtrl, defs.qosCtrl);
  gHw.wr(pipe + kSrcFormat, dpout::kFormatXrgb8888);
  gHw.wr(pipe + kUnpack, dpout::kUnpackBgra);
  gHw.wr(pipe + kOpMode, dpout::kOpModePeOvrd);
  gHw.wr(pipe + kUbwcError, 1u << 31);
  for (uint32_t ext : dpout::kPixExt) {
    gHw.wr(pipe + ext, 0u);
    gHw.wr(pipe + ext + 4u, 0u);
    gHw.wr(pipe + ext + 8u, srcSize);
  }
  gHw.wr(pipe + kSrcSize, srcSize);
  gHw.wr(pipe + kSrcXy, srcXy);
  gHw.wr(pipe + kOutSize, outSize);
  gHw.wr(pipe + kOutXy, outXy);
  gHw.wr(pipe + kSrc0Addr, iova);
  gHw.wr(pipe + kYStride0, stride);

  // 2. LM4 (single mixer, stage 0 = opaque DMA0)
  const uint64_t lm = dpout::kLmPa;
  gHw.wr(lm + kLmOpMode, gHw.rd(lm + kLmOpMode) & ~(1u << 31));
  gHw.wr(lm + kLmOutSize, lmSize);
  gHw.wr(lm + kLmBgSrcSel, dpout::kLmNoSource);
  gHw.wr(lm + kLmBorder0, 0u);
  gHw.wr(lm + kLmBorder1, 0u);
  const uint64_t st0 = lm + lmStage(0u);
  gHw.wr(st0 + kLmBlendOp, 0x00000100u);     // FG_CONST (0x3ff) + BG_CONST (0x000) -> opaque FG
  gHw.wr(st0 + kLmFgSrcSel, dpout::kLmSrcDma0);
  gHw.wr(st0 + kLmConstAlpha, 0x03ff0000u);
  for (unsigned s = 1u; s < kLmStages; ++s) {
    const uint64_t st = lm + lmStage(s);
    if (gHw.rd(st + kLmFgSrcSel) != dpout::kLmNoSource) {
      gHw.wr(st + kLmFgSrcSel, dpout::kLmNoSource);
      gHw.wr(st + kLmBlendOp, 0u);
      gHw.wr(st + kLmConstAlpha, 0u);
    }
  }

  // 3. INTF0 timing engine (still disabled) + PP4 mux
  const uint64_t in = dpout::kIntfPa;
  gHw.wr(in + kIntfEn, 0u);
  gHw.wr(in + kIntfHsyncCtl, t.hsync);
  gHw.wr(in + kIntfVsyncPeriod, t.vper);
  gHw.wr(in + kIntfVsyncWidth, t.vpw);
  gHw.wr(in + kIntfDispVStart, t.dvs);
  gHw.wr(in + kIntfDispVEnd, t.dve);
  gHw.wr(in + kIntfActVStart, t.avs);
  gHw.wr(in + kIntfActVEnd, t.ave);
  gHw.wr(in + kIntfDispHctl, t.dhctl);
  gHw.wr(in + kIntfActHctl, t.dhctl);
  gHw.wr(in + kIntfBorder, 0u);
  gHw.wr(in + kIntfUnderflowColor, 0x000000ffu);
  gHw.wr(in + kIntfHsyncSkew, 0u);
  gHw.wr(in + kIntfPolarity, t.pol);
  gHw.wr(in + kIntfCountEn, 3u);
  if (t.fetch) gHw.wr(in + kIntfProgFetch, t.fetch);
  gHw.wr(in + kIntfConfig,
         (gHw.rd(in + kIntfConfig) & ~(1u << 31)) | (1u << 29) | (1u << 30) | (t.fetch ? (1u << 31) : 0u));
  gHw.wr(in + kIntfPanelFormat, 0x0000213fu);
  gHw.wr(in + kIntfConfig2, t.cfg2);
  gHw.wr(in + kIntfDataHctl, t.ddhctl);
  gHw.wr(in + 0x68u, 0u); // INTF_ACTIVE_DATA_HCTL
  const uint32_t oldMux = gHw.rd(in + kIntfMux);
  if (!gDpOut.savedIntfMuxValid) {
    gDpOut.savedIntfMux = oldMux;
    gDpOut.savedIntfMuxValid = true;
  }
  gHw.wr(in + kIntfMux, (oldMux & ~0xfu) | dpout::kLmIdx); // bind PP4/LM4 -> INTF0

  // 4. CTL1 video mode + flush + enable INTF0
  const uint64_t c1 = dpout::kCtlPa;
  gHw.wr(c1 + kCtlTop, 0xfu << 28);
  gHw.wr(c1 + kCtlMerge3dActive, 0u);
  gHw.wr(c1 + kCtlDscActive, 0u);
  gHw.wr(c1 + kCtlWbActive, 0u);
  gHw.wr(c1 + kCtlCwbActive, 0u);
  gHw.wr(c1 + kCtlCdmActive, 0u);
  gHw.wr(c1 + kCtlIntfActive, 1u << dpout::kIntfIdx);
  gHw.wr(c1 + kCtlFetchActive, dpout::kPipeActiveBit);
  gHw.wr(c1 + kCtlPipeActive, dpout::kPipeActiveBit);
  gHw.wr(c1 + kCtlLayerActive, 1u << dpout::kLmIdx);
  gHw.wr(c1 + kCtlIntfFlush, 1u << dpout::kIntfIdx);
  gHw.barrier();
  gHw.wr(c1 + kCtlFlush, dpout::kFullFlushMask);
  gHw.barrier();

  const uint32_t f0 = gHw.rd(in + kIntfFrameCount);
  gHw.wr(in + kIntfEn, 1u);
  gHw.barrier();
  gDpOut.hwOn = true;
  gDpOut.width = w;
  gDpOut.height = h;
  gDpOut.activeIova = iova;
  gDpOut.activeStride = stride;
  if (iova == dpout::dpSlotIova(0u)) {
    gDpOut.slot0Iova = iova;
    gDpOut.slot0Stride = stride;
    gDpOut.shownSlot = 0;
    gDpOut.isUbwc = false;
  }

  unsigned waited = 0;
  for (; waited < 60 && (gHw.rd(c1 + kCtlFlush) & dpout::kFullFlushMask); ++waited) {
    IODelay(1000);
  }
  const uint32_t f1 = gHw.rd(in + kIntfFrameCount);
  const uint32_t fsr = gHw.smmuRd(gFlipper.plan.cb + smmu::kFsr);
  note("dpout: START %ux%u iova=0x%08x stride=%u flush=0x%08x(%ums) fr=%u->%u dpPhySel=0x%08x fsr=0x%08x",
       w, h, iova, stride, gHw.rd(c1 + kCtlFlush), waited, f0, f1,
       gHw.rd(kMdp + kTopDpPhyIntfSel), fsr);
  return true;
}

bool dpFlipSurfaceLocked(uint32_t iova, uint32_t stride,
                         uint16_t srcX, uint16_t srcY, uint16_t srcW, uint16_t srcH,
                         uint16_t dstX, uint16_t dstY, uint16_t dstW, uint16_t dstH,
                         const char **why)
{
  if (!gDpOut.hwOn || !gHw.mdss) {
    *why = "dpout not active";
    return false;
  }
  if (!iova || !stride) {
    *why = "bad flip iova/stride";
    return false;
  }
  if (!srcW) srcW = uint16_t(gDpOut.width);
  if (!srcH) srcH = uint16_t(gDpOut.height);
  if (!dstW) dstW = uint16_t(gDpOut.width);
  if (!dstH) dstH = uint16_t(gDpOut.height);
  if (srcW != dstW || srcH != dstH || uint32_t(dstX) + dstW > gDpOut.width || uint32_t(dstY) + dstH > gDpOut.height) {
    *why = "flip rect out of bounds";
    return false;
  }
  const uint64_t pipe = dpout::kPipePa;
  const uint32_t srcSize = (uint32_t(srcH) << 16) | srcW;
  gHw.wr(pipe + kSrcSize, srcSize);
  for (uint32_t ext : dpout::kPixExt) gHw.wr(pipe + ext + 8u, srcSize);
  gHw.wr(pipe + kSrcXy, (uint32_t(srcY) << 16) | srcX);
  gHw.wr(pipe + kOutSize, (uint32_t(dstH) << 16) | dstW);
  gHw.wr(pipe + kOutXy, (uint32_t(dstY) << 16) | dstX);
  gHw.wr(pipe + kSrc0Addr, iova);
  gHw.wr(pipe + kYStride0, stride);
  gHw.barrier();
  gHw.wr(dpout::kCtlPa + kCtlFlush, dpout::kPipeFlushBit);
  gHw.barrier();
  gDpOut.activeIova = iova;
  gDpOut.activeStride = stride;
  return true;
}


bool dpFlipIosurfaceLocked(Sm8750DpuDpOutRequest &r, const char **why)
{
  if (!gDpOut.hwOn || !gHw.mdss || !gFlipper.smmuOn) {
    *why = "dpout not active";
    return false;
  }
  const uint32_t w = gDpOut.width;
  const uint32_t h = gDpOut.height;
  uint16_t srcX = r.srcX, srcY = r.srcY;
  uint16_t srcW = r.srcW ? r.srcW : uint16_t(w);
  uint16_t srcH = r.srcH ? r.srcH : uint16_t(h);
  uint16_t dstX = r.dstX, dstY = r.dstY;
  uint16_t dstW = r.dstW ? r.dstW : uint16_t(w);
  uint16_t dstH = r.dstH ? r.dstH : uint16_t(h);

  int targetSlot = 0;
  uint32_t slotIova = gDpOut.slot0Iova;
  uint32_t stride = gDpOut.slot0Stride ? gDpOut.slot0Stride : (w * 4u);
  uint64_t offset = 0;
  uint64_t flagsBytes = 0;
  uint32_t flagsStride = 0;

  if (r.surface) {
    if (srcW != dstW || srcH != dstH || uint32_t(dstX) + dstW > w || uint32_t(dstY) + dstH > h) {
      *why = "dpout dma0 does not scale";
      return false;
    }
    if (!r.memory || !r.stride) {
      *why = "bad iosurface args";
      return false;
    }
    if (!dpEnsureTablesLocked(why)) return false;

    int found = -1;
    for (unsigned s = 1; s < dpout::kDpSlots; ++s) {
      if (gDpOut.surfSlots[s].surface == r.surface && gDpOut.surfSlots[s].memory == r.memory && gDpOut.surfSlots[s].cookie) {
        found = int(s);
        gDpOut.surfSlots[s].used = ++gDpOut.surfClock;
        break;
      }
    }
    if (found < 0) {
      int victim = -1;
      for (unsigned s = 1; s < dpout::kDpSlots; ++s) {
        if (int(s) == gDpOut.shownSlot) continue;
        if (!gDpOut.surfSlots[s].cookie) { victim = int(s); break; }
        if (victim < 0 || gDpOut.surfClock - gDpOut.surfSlots[s].used > gDpOut.surfClock - gDpOut.surfSlots[victim].used)
          victim = int(s);
      }
      if (victim < 0) {
        *why = "no free dp surf slot";
        return false;
      }
      if (gDpOut.surfSlots[victim].cookie) {
        dpUnmapSlotLocked(unsigned(victim));
        gHw.surfaceRelease(gDpOut.surfSlots[victim].cookie);
        gDpOut.surfSlots[victim] = {};
      }
      IOMemoryDescriptor *md = OSDynamicCast(IOMemoryDescriptor, static_cast<OSObject *>(r.memory));
      OSObject *surfObj = static_cast<OSObject *>(r.surface);
      if (!md || !surfObj) {
        *why = "bad md/surface cast";
        return false;
      }
      const Sm8750Prepared how = sm8750PrepareSurface(
          [md](bool readOnly) { return md->prepare(readOnly ? kIODirectionOut : kIODirectionNone) == kIOReturnSuccess; });
      if (how == sm8750PrepareNone) {
        *why = "dp surface prepare failed";
        return false;
      }
      unsigned pageCount = 0;
      if (!listPages(md, gDpOut.pagesScratch, dpout::kDpSlotPages - dpout::kDpGuardPages, &pageCount, why)) {
        md->complete();
        return false;
      }
      uint32_t mappedIova = 0;
      if (!dpMapSlotLocked(unsigned(victim), gDpOut.pagesScratch, pageCount, &mappedIova, why)) {
        md->complete();
        return false;
      }
      Cookie *c = static_cast<Cookie *>(IOMallocZero(sizeof(Cookie)));
      if (!c) {
        dpUnmapSlotLocked(unsigned(victim));
        md->complete();
        *why = "no cookie mem";
        return false;
      }
      c->surface = surfObj;
      c->memory = md;
      c->prepared = true;
      c->references = 1;
      surfObj->retain();
      md->retain();
      gDpOut.surfSlots[victim] = DpOutState::SurfSlot{r.surface, r.memory, c, ++gDpOut.surfClock, mappedIova};
      found = victim;
    }

    targetSlot = found;
    slotIova = gDpOut.surfSlots[found].iova;
    stride = r.stride;
    offset = r.offset;
    flagsBytes = r.flagsBytes;
    flagsStride = r.flagsStride;

    if (!r.producerComplete && flagsStride == 0 && gDpOut.surfSlots[found].cookie) {
      Cookie *c = static_cast<Cookie *>(gDpOut.surfSlots[found].cookie);
      IOMemoryMap *tm = c->memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
      if (tm && tm->getVirtualAddress() && tm->getLength() > offset) {
        const uint64_t avail = tm->getLength() - offset;
        const uint64_t need = uint64_t(srcH) * stride;
        gHw.clean(reinterpret_cast<const uint8_t *>(tm->getVirtualAddress()) + offset,
                  size_t(need < avail ? need : avail));
      }
      if (tm) tm->release();
    }
  } else {
    if (!slotIova) {
      *why = "slot0 not mapped";
      return false;
    }
    srcX = srcY = dstX = dstY = 0;
    srcW = dstW = uint16_t(w);
    srcH = dstH = uint16_t(h);
  }

  const bool compressed = (flagsStride != 0u);
  const uint64_t pipe = dpout::kPipePa;
  const uint32_t srcSize = (uint32_t(srcH) << 16) | srcW;

  if (compressed != gDpOut.isUbwc || gDpOut.dpFlips == 0) {
    if (compressed) {
      for (const ubwc::Word &uw : ubwc::kPipeWords) gHw.wr(pipe + uw.offset, uw.value);
      gHw.wr(pipe + kOpMode, dpout::kOpModePeOvrd | ubwc::kOpModeDecompress);
      gHw.wr(pipe + kSrcFormat, (dpout::kFormatXrgb8888 & ~ubwc::kFormatFrameMask) | ubwc::kFormatFrameUbwc);
    } else {
      const cursor::PipeDefaults &defs = gFlipper.cursorDefaults;
      gHw.wr(pipe + kFetchConfig, defs.fetchConfig);
      gHw.wr(pipe + kCdpCntl, defs.cdpCntl);
      gHw.wr(pipe + kCreqLut0, defs.creqLut0);
      gHw.wr(pipe + kCreqLut1, defs.creqLut1);
      gHw.wr(pipe + kUbwcStatic, 0u);
      gHw.wr(pipe + kUnpack, dpout::kUnpackBgra);
      gHw.wr(pipe + kOpMode, dpout::kOpModePeOvrd);
      gHw.wr(pipe + kSrcFormat, dpout::kFormatXrgb8888);
    }
  }

  if (compressed) {
    gHw.wr(pipe + kSrc2Addr, slotIova + uint32_t(offset));
    gHw.wr(pipe + kSrc0Addr, slotIova + uint32_t(offset + flagsBytes));
    gHw.wr(pipe + kYStride0, stride);
    gHw.wr(pipe + kYStride1, flagsStride);
    gHw.wr(pipe + kUbwcError, ubwc::kErrorClear);
  } else {
    gHw.wr(pipe + kSrc2Addr, 0u);
    gHw.wr(pipe + kSrc0Addr, slotIova + uint32_t(offset));
    gHw.wr(pipe + kYStride0, stride);
    gHw.wr(pipe + kYStride1, 0u);
  }

  gHw.wr(pipe + kSrcSize, srcSize);
  for (uint32_t ext : dpout::kPixExt) gHw.wr(pipe + ext + 8u, srcSize);
  gHw.wr(pipe + kSrcXy, (uint32_t(srcY) << 16) | srcX);
  gHw.wr(pipe + kOutSize, (uint32_t(dstH) << 16) | dstW);
  gHw.wr(pipe + kOutXy, (uint32_t(dstY) << 16) | dstX);
  gHw.barrier();
  gHw.wr(dpout::kCtlPa + kCtlFlush, dpout::kPipeFlushBit);
  gHw.barrier();

  bool latched = false;
  for (unsigned ms = 0; ms < 25; ++ms) {
    if (!(gHw.rd(dpout::kCtlPa + kCtlFlush) & dpout::kPipeFlushBit)) {
      latched = true;
      break;
    }
    IOSleep(1);
  }
  const uint32_t uerr = gHw.rd(pipe + kUbwcError);
  if (compressed && (uerr & 0x7fffffffu)) ++gDpOut.dpUbwcErrs;
  gDpOut.shownSlot = targetSlot;
  gDpOut.isUbwc = compressed;
  gDpOut.activeIova = slotIova + uint32_t(offset + flagsBytes);
  gDpOut.activeStride = stride;
  ++gDpOut.dpFlips;
  if (compressed) ++gDpOut.dpUbwcFlips;

  r.iovaOut = gDpOut.activeIova;
  r.latched = latched ? 1u : 0u;
  r.ubwcErr = uerr;
  if (gDpOut.dpFlips <= 4 || (gDpOut.dpFlips % 60) == 0) dpPublishInfo(uerr);
  if (gDpOut.dpFlips <= 4 || (gDpOut.dpFlips % 300) == 0) {
    note("dpout: flip #%llu slot=%d %s iova=0x%08x stride=%u flags=%llu/%u latched=%u ubwcErr=0x%08x fsr=0x%08x",
         (unsigned long long)gDpOut.dpFlips, targetSlot, compressed ? "UBWC" : "LINEAR",
         gDpOut.activeIova, stride, (unsigned long long)flagsBytes, flagsStride,
         latched ? 1u : 0u, uerr, gHw.smmuRd(gFlipper.plan.cb + smmu::kFsr));
  }
  return true;
}

bool dpStartBarsLocked(const Sm8750DpuDpTiming &tm, uint32_t *iovaOut, const char **why)
{
  const uint32_t w = tm.hdisplay;
  const uint32_t h = tm.vdisplay;
  if (!w || !h || w > dpout::kDpMaxWidth || h > 2160u) {
    *why = "invalid bars mode";
    return false;
  }
  const uint64_t bytes = uint64_t(w) * uint64_t(h) * 4ull;
  if (bytes == 0 || bytes > dpout::kDpSlotBytes - uint64_t(dpout::kDpGuardPages) * 4096ull) {
    *why = "bars exceeds 32MiB slot";
    return false;
  }
  if (!dpEnsureTablesLocked(why)) return false;

  if (gDpOut.hwOn) dpStopLocked();
  dpFreeBarsLocked();

  gDpOut.barsBuf = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, vm_size_t(bytes), PAGE_SIZE);
  if (!gDpOut.barsBuf) {
    *why = "alloc bars buf failed";
    return false;
  }
  gDpOut.barsMap = gDpOut.barsBuf->map();
  if (!gDpOut.barsMap || !gDpOut.barsMap->getVirtualAddress() || gDpOut.barsMap->getLength() < bytes) {
    dpFreeBarsLocked();
    *why = "map bars buf failed";
    return false;
  }
  uint32_t *px = reinterpret_cast<uint32_t *>(gDpOut.barsMap->getVirtualAddress());
  dpout::fillColorBarsBgra(px, w, h);
  gHw.clean(px, size_t(bytes));

  unsigned pageCount = 0;
  if (!listPages(gDpOut.barsBuf, gDpOut.pagesScratch, dpout::kDpSlotPages - dpout::kDpGuardPages, &pageCount, why)) {
    dpFreeBarsLocked();
    return false;
  }
  uint32_t iova = 0;
  if (!dpMapSlotLocked(0u, gDpOut.pagesScratch, pageCount, &iova, why)) {
    dpFreeBarsLocked();
    return false;
  }
  if (!dpStartPipeLocked(tm, iova, w * 4u, 0, 0, uint16_t(w), uint16_t(h), 0, 0, uint16_t(w), uint16_t(h), why)) {
    dpUnmapSlotLocked(0u);
    dpFreeBarsLocked();
    return false;
  }
  if (iovaOut) *iovaOut = iova;
  return true;
}

}  // namespace

bool dpOutFunction(const OSSymbol *name, void *request, IOReturn *result)
{
  if (!name || !name->isEqualTo(kSm8750DpuDpOutFunction)) return false;
  Sm8750DpuDpOutRequest *r = static_cast<Sm8750DpuDpOutRequest *>(request);
  if (!r || r->size < sizeof(Sm8750DpuDpOutRequest) || r->version != kSm8750DpuDpOutVersion) {
    *result = kIOReturnBadArgument;
    return true;
  }
  r->ok = 0;
  r->why[0] = 0;
  *result = kIOReturnSuccess;

  if (!__atomic_load_n(&gServing, __ATOMIC_ACQUIRE)) {
    dpSetWhy(*r, "dpu b1b not serving");
    return true;
  }
  IOLock *lock = ensureDpLock();
  if (!lock) {
    dpSetWhy(*r, "no dpout lock");
    return true;
  }
  IOLockLock(lock);

  const char *why = "";
  bool ok = false;
  switch (r->op) {
    case kSm8750DpuDpOpQuery:
      ok = true;
      break;
    case kSm8750DpuDpOpStartBars:
      ok = dpStartBarsLocked(r->timing, &r->iovaOut, &why);
      break;
    case kSm8750DpuDpOpStop:
      dpStopLocked();
      ok = true;
      break;
    case kSm8750DpuDpOpMapSlot:
      ok = dpMapSlotLocked(r->slot, r->pages, r->pageCount, &r->iovaOut, &why);
      break;
    case kSm8750DpuDpOpUnmapSlot:
      dpUnmapSlotLocked(r->slot);
      ok = true;
      break;
    case kSm8750DpuDpOpStartSurface:
      if (gDpOut.hwOn) dpStopLocked();
      ok = dpStartPipeLocked(r->timing, r->iova, r->stride,
                             r->srcX, r->srcY, r->srcW, r->srcH,
                             r->dstX, r->dstY, r->dstW, r->dstH, &why);
      break;
    case kSm8750DpuDpOpFlipSurface:
      ok = dpFlipSurfaceLocked(r->iova, r->stride,
                               r->srcX, r->srcY, r->srcW, r->srcH,
                               r->dstX, r->dstY, r->dstW, r->dstH, &why);
      break;
    case kSm8750DpuDpOpFlipIosurface:
      ok = dpFlipIosurfaceLocked(*r, &why);
      break;
    default:
      why = "unknown op";
      *result = kIOReturnBadArgument;
      break;
  }
  r->ok = ok ? 1u : 0u;
  dpSetWhy(*r, ok ? "ok" : why);
  dpFillStatus(*r);
  IOLockUnlock(lock);
  return true;
}

void flipRun(IOService *owner, const Survey &s, const SmmuSurvey &m, uint32_t smmuLevel)
{
  using sm8750irq::bootArg;
  gOwner = owner;
  flip::Config &cfg = gFlipper.cfg;
  cfg.level = bootArg("sm8750-dpu-flip", 1);
  if (cfg.level < 1) cfg.level = 1;
  if (cfg.level > 4) cfg.level = 4;
  cfg.flush = bootArg("sm8750-dpu-flush", 0);
  cfg.underrun = cfg.level < 4;   // serving counts underruns per frame (DpuFlip.h)
  cfg.summaryS = bootArg("sm8750-dpu-status", 0) ? 60 : 0;
  cfg.watchS = bootArg("sm8750-dpu-watch", 10);
  if (cfg.watchS > 3600) cfg.watchS = 3600;
  cfg.cadenceS = bootArg("sm8750-dpu-cadence", 0);
  if (cfg.cadenceS > 3600) cfg.cadenceS = 3600;
  stage(6, "B1b: zero-copy flips (docs/drivers/dpu.md section 8)");
  note("B1b: sm8750-dpu-flip=%u irq=%u flush=%#x underrun-stops-ladder=%u latch=%u ms watch=%u s smmu=%u cadence=%u s", cfg.level,
       cfg.irq, cfg.flush, cfg.underrun, cfg.latchMs, cfg.watchS, smmuLevel, cfg.cadenceS);
  IOMemoryMap *mdss = mapIo(kMdss, kMdp + kMdpBytes - kMdss);
  if (!mdss) {
    stage(-6, "B1b: the MDSS/DPU block does not map");
    publish("failed: no mapping");
    return;
  }
  gHw.mdss = uintptr_t(mdss->getVirtualAddress());
  // The SMMU pages: page 0, and the bank the survey found for stream 0x800 (its page is the only one ever stored to).
  bool identity = false;
  const SmmuEntry *e = nullptr;
  for (unsigned i = 0; i < m.count && !e; ++i)
    if (smrCovers(m.found[i].smr, kStreamDpu)) e = &m.found[i];
  if (cfg.level >= 3 && e && !m.error && ((e->s2cr >> 16) & 3u) == 0 && (e->s2cr & 0xffu) < m.banks) {
    IOMemoryMap *p0 = mapIo(kSmmu, 0x1000);
    gHw.bankOff = (m.pages + (e->s2cr & 0xffu)) * 4096;
    IOMemoryMap *pb = gHw.bankOff + 0x1000 <= kSmmuBytes ? mapIo(kSmmu + gHw.bankOff, 0x1000) : nullptr;
    if (!p0 || !pb) {
      stage(-6, "B1b: the SMMU's page 0 or the DPU bank's page does not map");
      publish("failed: SMMU pages");
      return;
    }
    gHw.smmu0 = uintptr_t(p0->getVirtualAddress());
    gHw.bank = uintptr_t(pb->getVirtualAddress());
    if (route(m) == Route::bankOn) {
      if (smmuLevel >= 3) {
        unsigned walks = 0;
        uint64_t bad = 0;
        identity = flip::splashIdentity(e->bank, tableLoad64, &walks, &bad);
        if (identity) note("B1b: the boot loader's tables map the boot framebuffer to itself (%u walks)", walks);
        else note("B1b: the boot loader's tables do NOT map the boot framebuffer to itself (first at iova %#llx, %u walks)", (unsigned long long)bad, walks);
      } else {
        note("B1b: the DPU's bank translates (the boot loader's tables): sm8750-dpu-smmu=3 walks them before it is taken over");
      }
    }
  }
  IOLock *lock = flipTransactionLock();
  const OSSymbol *symbol = OSSymbol::withCStringNoCopy(kSm8750DpuFlipFunction);
  const OSSymbol *vsyncSym = OSSymbol::withCStringNoCopy(kSm8750DpuVsyncFunction);
  if (!lock || !ensureIntrLock() || !symbol || !vsyncSym) {
    stage(-6, "B1b: no lock");
    publish("failed: no lock");
    return;
  }
  __atomic_store_n(&gSymbol, symbol, __ATOMIC_RELEASE);
  __atomic_store_n(&gVsyncSymbol, vsyncSym, __ATOMIC_RELEASE);
  if (cfg.level == 4) registerCleanSkipSysctl();   // machdep.sm8750_dpu_clean_skip=0: every flip cleans whole
  gFlipper.pages = static_cast<uint64_t *>(IOMalloc(smmu::kSlotPages * sizeof(uint64_t)));   // kept for the boot
  stage(7, cfg.level == 1 ? "B1b step 1: the boot framebuffer's addresses flushed again"
           : cfg.level == 2 ? "B1b step 2: the boot framebuffer shifted by 64 rows and back"
           : cfg.level == 3 ? "B1b step 3: the DPU's SMMU bank in place and a test pattern"
                            : "B1b step 4: the DPU's SMMU bank in place and flips for NativeGopDisplay");
  IOLockLock(lock);
  const bool ok = gFlipper.ladder(s, m, identity);
  const bool ready = gFlipper.state == flip::State::ready;
  IOLockUnlock(lock);
  note("B1b: %llu DPU stores, %llu SMMU stores (all to bank page %#x), %llu refused stores", (unsigned long long)gHw.stores,
       (unsigned long long)gHw.smmuStores, gHw.bankOff, (unsigned long long)gHw.refusedStores);
  char what[160];
  snprintf(what, sizeof what, "step %u %s%s%s", cfg.level, ok ? (ready ? "serving" : "passed") : "failed", gFlipper.failure ? ": " : "",
           gFlipper.failure ? gFlipper.failure : "");
  publish(what);
  if (!ok) {
    stage(-7, "B1b: a step failed (the lines above say which); the boot framebuffer stays");
    return;
  }
  stage(8, ready ? "B1b: serving" : "B1b: done");
  if (!ready) return;
  __atomic_store_n(&gServing, true, __ATOMIC_RELEASE);
  // The watch: every sm8750-dpu-watch s while a surface is on the panel, else asleep until one is (an idle desktop on the boot
  // framebuffer wakes nothing here).
  for (;;) {
    const uint32_t seen = gWatch.now();   // before the look: a surface shown after it wakes the wait below
    IOLockLock(lock);
    const bool paused = __atomic_load_n(&gPanelPaused, __ATOMIC_ACQUIRE);
    if (!paused) gFlipper.watch();
    const bool watching = !paused && gFlipper.watching();
    const WatchState watched = watchState();
    IOLockUnlock(lock);
    publishWatchProperties(watched);
    gWatch.wait(seen, watching ? cfg.watchS * 1000 : 3600u * 1000);
  }
}

}  // namespace sm8750dpu
