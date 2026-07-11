#include "zipfian_random.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <vector>

#define ROW_COUNT 10'000'000
#define TX_COUNT 1'000'000 // 4M for Caracal
#define ROW_PER_TX 10
#define NrMSBContentionKey 6

using Rand = foedus::assorted::ZipfianRandom;

#ifdef RR_MVCC
// Approach B (MVCC / Bohm CC layer): per-row predecessor-writer rank, computed
// offline in serial (log) order. g_wcount[key] = number of prior writers of
// that key; a read at rank r observes version r, a writer at rank r produces
// version r+1. Recorded per access so the runtime can serve reads from the
// version chain without a Verona edge to a later writer.
static std::vector<uint32_t> g_wcount;
#endif

// Contention: 7 keys of 10 are chosen from 77 (2^7) set of 10M (2^24)
// nr_lsb is 17 (24-7) to mask 7 keys into a fixed space.
std::array<uint32_t, ROW_PER_TX> gen_keys(Rand* r, int contention)
{
  int nr_lsb = 63 - __builtin_clzll(ROW_COUNT) - NrMSBContentionKey;
  size_t mask = 0;
  if (nr_lsb > 0)
    mask = (1 << nr_lsb) - 1;

  int NrContKey = 0;
  if (contention)
    NrContKey = 7;

  std::array<uint32_t, ROW_PER_TX> keys;
  for (int i = 0; i < ROW_PER_TX; i++)
  {
  again:
    keys[i] = r->next() % ROW_COUNT;
    // if branch below skip the idx-0, i.e., the most contended key
    // since "& mask" will opt it out, thus keys are [1, 10M-1]
    // To stay consistent w/ Caracal, we keep these here.
    if (i < NrContKey)
    {
      keys[i] &= ~mask;
    }
    else
    {
      if ((keys[i] & mask) == 0)
        goto again;
    }
    for (int j = 0; j < i; j++)
      if (keys[i] == keys[j])
        goto again;
  }

  return keys;
}

// all_writes: 1 => every row written (0% reads); 0 => ~80% reads (2 writes/10).
// Deterministically seeded (fixed seed, no random_device) so that regenerating
// the log for different build variants yields the SAME workload -- required for a
// fair baseline-vs-A/B/C comparison, since each variant regenerates its own log.
uint16_t gen_write_set(int all_writes)
{
  if (all_writes)
    return static_cast<uint16_t>((1 << 10) - 1);

  static std::mt19937 g(0x5EED1238u); // fixed seed: reproducible across runs
  std::vector<uint8_t> binDigits = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1};
  uint16_t result = 0;
  std::shuffle(binDigits.begin(), binDigits.end(), g);

  for (uint8_t digit : binDigits)
    result = (result << 1) | digit;

  return result;
}

// hot_keys: 1 => 7/10 keys drawn from a small hot set (contention).
// all_writes: see gen_write_set. Decoupled so we can produce read-heavy AND
// contended workloads (hot_keys=1, all_writes=0) -- the config where read-read
// concurrency (approach A) has real serialization to eliminate.
void gen_bin_txn(Rand* rand, std::ofstream* f, int hot_keys, int all_writes)
{
  auto keys = gen_keys(rand, hot_keys);
  auto ws = gen_write_set(all_writes);
  int padding = 86;

  // pack
  for (const uint32_t& key : keys)
  {
    for (size_t i = 0; i < sizeof(uint32_t); i++)
    {
      uint8_t byte = (key >> (i * 8)) & 0xFF;
      f->write(reinterpret_cast<const char*>(&byte), sizeof(uint8_t));
    }
  }

  f->write(reinterpret_cast<const char*>(&ws), sizeof(uint16_t));

#ifdef RR_MVCC
  // Emit per-row predecessor-writer rank (10 x uint32), then advance the writer
  // counts for the rows this txn writes. Record grows 128 -> 168 bytes; padding
  // (space the runtime fills with cown_ptrs) is unchanged.
  for (int i = 0; i < ROW_PER_TX; i++)
  {
    uint32_t rank = g_wcount[keys[i]];
    for (size_t b = 0; b < sizeof(uint32_t); b++)
    {
      uint8_t byte = (rank >> (b * 8)) & 0xFF;
      f->write(reinterpret_cast<const char*>(&byte), sizeof(uint8_t));
    }
  }
  for (int i = 0; i < ROW_PER_TX; i++)
    if (ws & (1u << i))
      g_wcount[keys[i]]++;
#endif

  for (int i = 0; i < padding; i++)
  {
    uint8_t zeroByte = 0x00;
    f->write(reinterpret_cast<const char*>(&zeroByte), sizeof(uint8_t));
  }
}

int main(int argc, char** argv)
{
  if (argc != 5 || strcmp(argv[1], "-d") != 0 || strcmp(argv[3], "-c") != 0)
  {
    fprintf(stderr, "Usage: ./program -d distribution -c contention\n");
    return -1;
  }

  double zipf_s = 0;
  if (!strcmp(argv[2], "zipfian"))
  {
    zipf_s = 0.9;
    printf("generating w/ zipfian distribution\n");
  }
  else if (strcmp(argv[2], "uniform"))
    fprintf(stderr, "distribution should be uniform or zipfian\n");

  // Two independent dimensions: hot_keys (contention) and all_writes (ratio).
  //   no_cont   : hot_keys=0, all_writes=0  -> ~80% reads, no contention (stock)
  //   cont      : hot_keys=1, all_writes=1  -> all writes, contended (Caracal-style)
  //   read_cont : hot_keys=1, all_writes=0  -> ~80% reads, CONTENDED  <-- A's sweet spot
  int hot_keys = 0, all_writes = 0;
  if (!strcmp(argv[4], "cont"))
  {
    hot_keys = 1; all_writes = 1;
    printf("generating w/ contended accesses (all-writes)\n");
  }
  else if (!strcmp(argv[4], "read_cont"))
  {
    hot_keys = 1; all_writes = 0;
    printf("generating w/ contended accesses, read-heavy (~80%% reads)\n");
  }
  else
  {
    printf("generating w/ No contended accesses (~80%% reads)\n");
  }

  Rand rand;
  rand.init(ROW_COUNT, zipf_s, 1238);

#ifdef RR_MVCC
  g_wcount.assign(ROW_COUNT, 0);
#endif

  char log_name[50];
  snprintf(log_name, sizeof(log_name), "ycsb_%s_%s.txt", argv[2], argv[4]);
  
  std::ofstream outLog(log_name, std::ios::binary);
  uint32_t count = TX_COUNT;
  outLog.write(reinterpret_cast<const char*>(&count), sizeof(uint32_t));

  for (int i = 0; i < TX_COUNT; i++)
  {
    gen_bin_txn(&rand, &outLog, hot_keys, all_writes);
  }

  outLog.close();
  return 0;
}
