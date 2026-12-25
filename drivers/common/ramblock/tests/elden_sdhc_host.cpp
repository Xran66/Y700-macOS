// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../EldenSdhc.h"
#include <cassert>
#include <cstdio>
#include <cstring>

int main() {
  using namespace elden_sdhc;

  // 1. Read-only first policy
  assert(!allowWriteForMode(kModeDisabled));
  assert(!allowWriteForMode(kModeReadOnly));
  assert(allowWriteForMode(kModeReadWrite));
  assert(!allowWriteForMode(3u));

  // 2. TLMM SDC2 pin ctl encoding (pinctrl-sm8750.c)
  assert(kTlmmSdcc2On == 0x00001e92u);
  assert(kTlmmSdcc2Off == 0x00000a00u);

  // 3. GCC RCG frequency accuracy
  assert(rcgEffectiveHz(kClk400kHz) == 400000ULL);
  assert(rcgEffectiveHz(kClk25MHz) == 25000000ULL);
  assert(rcgEffectiveHz(kClk50MHz) == 50000000ULL);

  // 4. cmd-db lookup for ldob9 / ldob8
  uint8_t db[256] = {};
  auto *hdr = reinterpret_cast<CmdDbHeader *>(db);
  hdr->magic = kCmdDbMagic;
  hdr->header[0].slv_id = 4;
  hdr->header[0].header_offset = 0;
  hdr->header[0].cnt = 2;
  auto *ents = reinterpret_cast<CmdDbEntry *>(db + sizeof(CmdDbHeader));
  std::memcpy(ents[0].id, "ldob9", 5);
  ents[0].addr = 0x30580u;
  std::memcpy(ents[1].id, "ldob8", 5);
  ents[1].addr = 0x30500u;
  assert(cmdDbLookup(db, sizeof(db), "ldob9") == 0x30580u);
  assert(cmdDbLookup(db, sizeof(db), "ldob8") == 0x30500u);
  assert(cmdDbLookup(db, sizeof(db), "ldob7") == 0u);

  // 5. CSD v2.0 SDXC 128 GiB decode: C_SIZE = 244187 -> (244187+1)*1024 = 250048512 sectors
  uint32_t csd[4] = {};
  csd[3] = 1u << 22;
  csd[1] = 244187u << 8;
  uint64_t sectors = 0;
  assert(decodeCsdSectors(csd, &sectors) == 1);
  assert(sectors == 244188ULL * 1024ULL);

  // 6. CID product string decode ("SC128", MID=0x03)
  uint32_t cid[4] = {};
  cid[3] = 0x03u << 16;
  cid[2] = (uint32_t('S') << 24) | (uint32_t('C') << 16) | (uint32_t('1') << 8) | uint32_t('2');
  cid[1] = uint32_t('8') << 24;
  uint8_t mid = 0;
  char pnm[6] = {};
  decodeCidProduct(cid, &mid, pnm);
  assert(mid == 0x03u);
  assert(std::strcmp(pnm, "SC128") == 0);

  std::puts("elden_sdhc_host: ALL PASS");
  return 0;
}
