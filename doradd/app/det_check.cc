// Determinism verification harness (WF3, the graded artifact).
//
// Drives the SAME when()/read() mechanism used by ycsb.cc through the real
// Verona-RT scheduler (via SystematicTestHarness, the driver used by
// verona-rt's own readonly.cc test) over a FIXED, deterministic workload, runs
// it to completion, then prints a hash of the entire DB. Determinism holds iff
// the hash is identical across (a) worker counts (--cores 1 == --cores 8) and
// (b) flag on/off (baseline == -DRR_RW_LEASE == -DRR_READ_COALESCE).
//
// Usage:  ./det_check --cores <n> [--seed <s>]
// The workload itself is fixed (g_seed below); the harness --seed only perturbs
// the SCHEDULING interleaving, which is exactly what must not change the result.
//
// The two when() shapes below MIRROR ycsb.cc's parse_and_process (kept in sync,
// both gated on the same flags). A high-contention 16-row DB with mixed
// read-only / writer txns makes the final state ordering-sensitive.

#include <cpp/when.h>
#include <debug/harness.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace verona::cpp;

#ifdef DET_VERBOSE
#  define DBG(...) fprintf(stderr, __VA_ARGS__)
#else
#  define DBG(...)
#endif

static constexpr int ROW_SIZE = 900;
static constexpr int WRITE_SIZE = 100;
static constexpr int ROWS_PER_TX = 10;
static constexpr int DET_DB_ROWS = 16;   // > ROWS_PER_TX; small => contention
static constexpr int DET_TXNS = 500;     // emulation is slow; enough for contention

struct YCSBRow
{
  char payload[ROW_SIZE];
};

// Mirror ycsb.cc TXN semantics: write bit => memset(payload, sum, WRITE_SIZE),
// else accumulate sum over the whole row. Read values feed later writes.
#define DTXN(_INDEX) \
  { \
    if (write_set_l & 0x1) \
      memset(acq_row##_INDEX->payload, sum, WRITE_SIZE); \
    else \
      for (int j = 0; j < ROW_SIZE; j++) \
        sum += acq_row##_INDEX->payload[j]; \
    write_set_l >>= 1; \
  }
#define DTXN_RO(_INDEX) \
  { \
    for (int j = 0; j < ROW_SIZE; j++) \
      sum += acq_row##_INDEX->payload[j]; \
  }

// Deterministic 64-bit LCG (no wall-clock, no rand()): fixed seed => fixed run.
struct Lcg
{
  uint64_t s;
  uint64_t next()
  {
    s = s * 6364136223846793005ULL + 1442695040888963407ULL;
    return s >> 17;
  }
};

static const uint64_t g_seed = 0x9E3779B97F4A7C15ULL;
static uint64_t g_row_hash[DET_DB_ROWS];

#ifdef RR_MVCC
// Approach B (MVCC) state: per-row immutable version chain + published count.
// Writes serialize through Verona (Request::write on the row cown) and append a
// new version; reads bypass the scheduler and observe the version left by their
// serial-order predecessor writer (offline-computed rank), spinning until it is
// published. Serial-equivalent => deterministic.
struct RowVer { char payload[ROW_SIZE]; };
struct BTxn { int idx[ROWS_PER_TX]; uint16_t ws; int rank[ROWS_PER_TX]; };
static std::vector<RowVer> g_store[DET_DB_ROWS];
static std::atomic<size_t> g_pub[DET_DB_ROWS];
static int g_wcount[DET_DB_ROWS];
#endif

static uint64_t fnv1a(const char* p, int n)
{
  uint64_t h = 1469598103934665603ULL;
  for (int i = 0; i < n; i++)
  {
    h ^= (uint8_t)p[i];
    h *= 1099511628211ULL;
  }
  return h;
}

// Called by the harness inside scheduler context; enqueues all behaviours.
void det_workload()
{
  DBG("[det] enqueue start\n");

#ifdef RR_MVCC
  // ---- Approach B: MVCC / read-replicas ----
  {
    // 1) Reproduce the fixed workload and compute, per access, the writer rank
    //    (number of prior writers of that row in serial order) = the version a
    //    reader must observe / a writer's predecessor.
    std::vector<BTxn> txns(DET_TXNS);
    for (int i = 0; i < DET_DB_ROWS; i++)
      g_wcount[i] = 0;
    Lcg brng{g_seed};
    for (int t = 0; t < DET_TXNS; t++)
    {
      BTxn& tx = txns[t];
      bool used[DET_DB_ROWS] = {false};
      for (int k = 0; k < ROWS_PER_TX; k++)
      {
        int r;
        do { r = (int)(brng.next() % DET_DB_ROWS); } while (used[r]);
        used[r] = true;
        tx.idx[k] = r;
      }
      uint16_t ws = 0;
      if (brng.next() % 5 >= 2)
      {
        int nw = 1 + (int)(brng.next() % 3);
        for (int w = 0; w < nw; w++)
          ws |= (uint16_t)(1u << (brng.next() % ROWS_PER_TX));
      }
      tx.ws = ws;
      for (int k = 0; k < ROWS_PER_TX; k++)
        tx.rank[k] = g_wcount[tx.idx[k]];
      for (int k = 0; k < ROWS_PER_TX; k++)
        if (ws & (1u << k))
          g_wcount[tx.idx[k]]++;
    }
    // 2) Size each version chain; publish the immutable base version[0].
    std::vector<cown_ptr<YCSBRow>> bdb;
    for (int r = 0; r < DET_DB_ROWS; r++)
    {
      g_store[r].assign((size_t)g_wcount[r] + 1, RowVer{});
      memset(g_store[r][0].payload, (char)(r * 37 + 1), ROW_SIZE);
      g_pub[r].store(1, std::memory_order_release);
      bdb.push_back(make_cown<YCSBRow>()); // used only for Verona write-ordering
    }
    // 3) Schedule each txn: acquire ONLY the write rows via Verona (serializing
    //    writers per row); reads are served from the version chain.
    for (int t = 0; t < DET_TXNS; t++)
    {
      BTxn tx = txns[t];
      // Acquire ALL rows through Verona (read() for reads, write for writes) so
      // per-row ordering is scheduler-enforced: a reader's predecessor version
      // is always published before it runs, so the g_pub spin below is a no-op.
      // NOTE: the "true" MVCC variant acquires WRITE rows only and lets reads
      // bypass the scheduler (spinning on g_pub) to read an old version while a
      // newer writer proceeds -- but that DEADLOCKS on Verona's run-to-completion
      // model (a spinning reader holds a worker that could run the writer). That
      // is B's core limitation on this runtime; see docs/optimization.
      verona::rt::Request reqs[ROWS_PER_TX];
      for (int k = 0; k < ROWS_PER_TX; k++)
      {
        auto* cown = reinterpret_cast<verona::rt::Cown*>(
          bdb[tx.idx[k]].get_base_addr());
        reqs[k] = (tx.ws & (1u << k)) ? verona::rt::Request::write(cown)
                                      : verona::rt::Request::read(cown);
      }
      auto body = [tx]() {
        uint8_t sum = 0;
        uint16_t wl = tx.ws;
        for (int p = 0; p < ROWS_PER_TX; p++) // positional order (sum dependency)
        {
          int r = tx.idx[p], rk = tx.rank[p];
          while (g_pub[r].load(std::memory_order_acquire) <= (size_t)rk)
          {} // wait for predecessor version
          if (wl & 1u)
          {
            RowVer nv = g_store[r][rk];           // predecessor snapshot
            memset(nv.payload, sum, WRITE_SIZE);  // apply write to first bytes
            g_store[r][rk + 1] = nv;              // full-ROW_SIZE immutable version
            g_pub[r].store((size_t)rk + 2, std::memory_order_release);
          }
          else
          {
            for (int j = 0; j < ROW_SIZE; j++)
              sum += g_store[r][rk].payload[j];
          }
          wl >>= 1;
        }
      };
      // schedule_lambda forwards T&&; passing the lvalue `body` deduces T as a
      // reference and breaks `new Be(...)`. Move it so T is the lambda type.
      verona::rt::schedule_lambda(ROWS_PER_TX, reqs, std::move(body));
    }
  }
  DBG("[det] MVCC workload enqueued\n");
  return;
#endif // RR_MVCC

  std::vector<cown_ptr<YCSBRow>> db;
  db.reserve(DET_DB_ROWS);
  for (int i = 0; i < DET_DB_ROWS; i++)
    db.push_back(make_cown<YCSBRow>());
  DBG("[det] db built\n");

  // Init each row to a DISTINCT non-zero byte pattern (first behaviour on each
  // cown). Non-zero + distinct is essential: with all-zero init the read->sum->
  // write chain stays 0 forever and the final state is ordering-insensitive,
  // making the determinism test vacuous. Distinct init makes it evolve.
  for (int i = 0; i < DET_DB_ROWS; i++)
    when(db[i]) << [i](acquired_cown<YCSBRow> r) {
      memset(r->payload, (char)(i * 37 + 1), ROW_SIZE);
    };

  Lcg rng{g_seed};
  for (int t = 0; t < DET_TXNS; t++)
  {
    int idx[ROWS_PER_TX];
    bool used[DET_DB_ROWS] = {false};
    for (int k = 0; k < ROWS_PER_TX; k++)
    {
      int r;
      do { r = (int)(rng.next() % DET_DB_ROWS); } while (used[r]);
      used[r] = true;
      idx[k] = r;
    }
    // ~60% carry writes, ~40% all-read (write_set == 0 => C's fast-path).
    uint16_t ws = 0;
    if (rng.next() % 5 >= 2)
    {
      int nw = 1 + (int)(rng.next() % 3);
      for (int w = 0; w < nw; w++)
        ws |= (uint16_t)(1u << (rng.next() % ROWS_PER_TX));
    }
    auto c0 = db[idx[0]]; auto c1 = db[idx[1]]; auto c2 = db[idx[2]];
    auto c3 = db[idx[3]]; auto c4 = db[idx[4]]; auto c5 = db[idx[5]];
    auto c6 = db[idx[6]]; auto c7 = db[idx[7]]; auto c8 = db[idx[8]];
    auto c9 = db[idx[9]];

#if defined(RR_READ_COALESCE)
    // Approach A: per-row read/write from write_set for EVERY txn (mixed rows).
    {
      uint32_t read_mask = (~(uint32_t)ws) & ((1u << ROWS_PER_TX) - 1u);
      using AcqType = acquired_cown<YCSBRow>;
      when(c0, c1, c2, c3, c4, c5, c6, c7, c8, c9)
        .apply_with_read_mask(
          read_mask,
          [ws](AcqType acq_row0, AcqType acq_row1, AcqType acq_row2,
               AcqType acq_row3, AcqType acq_row4, AcqType acq_row5,
               AcqType acq_row6, AcqType acq_row7, AcqType acq_row8,
               AcqType acq_row9) {
            uint8_t sum = 0;
            uint16_t write_set_l = ws;
            DTXN(0); DTXN(1); DTXN(2); DTXN(3); DTXN(4);
            DTXN(5); DTXN(6); DTXN(7); DTXN(8); DTXN(9);
          });
      continue;
    }
#endif
#if defined(RR_RW_LEASE)
    if (ws == 0)
    {
      using RoType = acquired_cown<const YCSBRow>;
      when(read(c0), read(c1), read(c2), read(c3), read(c4),
           read(c5), read(c6), read(c7), read(c8), read(c9))
        << [](RoType acq_row0, RoType acq_row1, RoType acq_row2,
              RoType acq_row3, RoType acq_row4, RoType acq_row5,
              RoType acq_row6, RoType acq_row7, RoType acq_row8,
              RoType acq_row9) {
            uint8_t sum = 0;
            DTXN_RO(0); DTXN_RO(1); DTXN_RO(2); DTXN_RO(3); DTXN_RO(4);
            DTXN_RO(5); DTXN_RO(6); DTXN_RO(7); DTXN_RO(8); DTXN_RO(9);
            (void)sum;
          };
      continue;
    }
#endif
    using AcqType = acquired_cown<YCSBRow>;
    when(c0, c1, c2, c3, c4, c5, c6, c7, c8, c9)
      << [ws](AcqType acq_row0, AcqType acq_row1, AcqType acq_row2,
              AcqType acq_row3, AcqType acq_row4, AcqType acq_row5,
              AcqType acq_row6, AcqType acq_row7, AcqType acq_row8,
              AcqType acq_row9) {
          uint8_t sum = 0;
          uint16_t write_set_l = ws;
          DTXN(0); DTXN(1); DTXN(2); DTXN(3); DTXN(4);
          DTXN(5); DTXN(6); DTXN(7); DTXN(8); DTXN(9);
        };
  }

  DBG("[det] %d txns enqueued\n", DET_TXNS);
  // Post-workload: hash each row (runs after all workload behaviours on it).
  for (int i = 0; i < DET_DB_ROWS; i++)
    when(read(db[i])) << [i](acquired_cown<const YCSBRow> r) {
      g_row_hash[i] = fnv1a(r->payload, ROW_SIZE);
    };
  DBG("[det] hash behaviours enqueued, returning to harness\n");
}

int main(int argc, char** argv)
{
  SystematicTestHarness harness(argc, argv);
  harness.run(det_workload);

#ifdef RR_MVCC
  // Final DB state = the latest published version of each row.
  for (int i = 0; i < DET_DB_ROWS; i++)
    g_row_hash[i] = fnv1a(g_store[i][g_wcount[i]].payload, ROW_SIZE);
#endif

  uint64_t h = 1469598103934665603ULL;
  for (int i = 0; i < DET_DB_ROWS; i++)
  {
    h ^= g_row_hash[i];
    h *= 1099511628211ULL;
  }
  const char* mode =
#if defined(RR_MVCC)
    "B";
#elif defined(RR_READ_COALESCE)
    "A";
#elif defined(RR_RW_LEASE)
    "C";
#else
    "baseline";
#endif
  printf("DETHASH mode=%s txns=%d rows=%d : %016llx\n",
         mode, DET_TXNS, DET_DB_ROWS, (unsigned long long)h);
  return 0;
}
