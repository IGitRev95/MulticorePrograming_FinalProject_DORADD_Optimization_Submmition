#include "ycsb/constants.hpp"
#include "ycsb/db.hpp"
#include "pipeline.hpp"
#include "txcounter.hpp"

#include <thread>

#define GET_COWN(_INDEX) \
  auto&& row##_INDEX = get_cown_ptr_from_addr<YCSBRow>( \
    reinterpret_cast<void*>(txm->cown_ptrs[_INDEX]));
#define GET_ROW(_INDEX) \
  auto&& row##_INDEX = index->get_row(txm->indices[_INDEX]);
#define TXN(_INDEX) \
  { \
    if (write_set_l & 0x1) \
      memset(acq_row##_INDEX->payload, sum, WRITE_SIZE); \
    else \
    { \
      for (int j = 0; j < ROW_SIZE; j++) \
        sum += acq_row##_INDEX->payload[j]; \
    } \
    write_set_l >>= 1; \
  }
#ifdef RR_RW_LEASE
// Approach C: read-only checksum of a read-acquired (const) row.
#  define TXN_RO(_INDEX) \
    { \
      for (int j = 0; j < ROW_SIZE; j++) \
        sum += acq_row##_INDEX->payload[j]; \
    }
#endif
#ifdef LOG_LATENCY
#  define M_LOG_LATENCY() \
    { \
      TxCounter::instance().log_latency(init_time); \
      TxCounter::instance().incr(); \
    }
#else
#  define M_LOG_LATENCY() \
    { \
      TxCounter::instance().incr(); \
    }
#endif

struct YCSBRow
{
  char payload[ROW_SIZE];
};

struct __attribute__((packed)) YCSBTransactionMarshalled
{
  uint32_t indices[ROWS_PER_TX];
  uint16_t write_set;
#ifdef RR_MVCC
  // Approach B: per-row predecessor-writer rank from the generator's offline
  // Bohm CC layer (-DRR_MVCC). Record grows 128 -> 168 bytes.
  uint32_t rank[ROWS_PER_TX];
#endif
  uint64_t cown_ptrs[ROWS_PER_TX];
  uint8_t pad[6];
};
#ifdef RR_MVCC
static_assert(sizeof(YCSBTransactionMarshalled) == 168);
#else
static_assert(sizeof(YCSBTransactionMarshalled) == 128);
#endif

struct YCSBTransaction
{
public:
  static Index<YCSBRow>* index;

  static int prepare_cowns(char* input)
  {
    auto txm = reinterpret_cast<YCSBTransactionMarshalled*>(input);

    for (int i = 0; i < ROWS_PER_TX; i++)
    {
      auto&& cown = index->get_row(txm->indices[i]);
      txm->cown_ptrs[i] = cown.get_base_addr();
    }

    return sizeof(YCSBTransactionMarshalled);
  }

  static int prefetch_cowns(const char* input)
  {
    auto txm = reinterpret_cast<const YCSBTransactionMarshalled*>(input);

    for (int i = 0; i < ROWS_PER_TX; i++)
      __builtin_prefetch(
        reinterpret_cast<const void*>(txm->cown_ptrs[i]), 1, 3);

    return sizeof(YCSBTransactionMarshalled);
  }

#ifdef RPC_LATENCY
  static int parse_and_process(const char* input, ts_type init_time)
#else
  static int parse_and_process(const char* input)
#endif // RPC_LATENCY
  {
    const YCSBTransactionMarshalled* txm =
      reinterpret_cast<const YCSBTransactionMarshalled*>(input);

    auto ws_cap = txm->write_set;

#if defined(INDEXER) || defined(TEST_TWO)
    GET_COWN(0);
    GET_COWN(1);
    GET_COWN(2);
    GET_COWN(3);
    GET_COWN(4);
    GET_COWN(5);
    GET_COWN(6);
    GET_COWN(7);
    GET_COWN(8);
    GET_COWN(9);
#else
    GET_ROW(0);
    GET_ROW(1);
    GET_ROW(2);
    GET_ROW(3);
    GET_ROW(4);
    GET_ROW(5);
    GET_ROW(6);
    GET_ROW(7);
    GET_ROW(8);
    GET_ROW(9);
#endif

#ifdef RR_READ_COALESCE
    // Approach A -- per-row read/write acquire chosen from write_set at runtime.
    // read_mask = ~write_set over the row bits: rows the txn only reads are
    // read-acquired (concurrent with other readers), written rows stay exclusive.
    // Determinism holds because read_mask and the TXN write-branch share the same
    // write_set, so a read-acquired row is provably never memset.
    {
      uint32_t read_mask =
        (~(uint32_t)ws_cap) & ((1u << ROWS_PER_TX) - 1u);
      using AcqType = acquired_cown<YCSBRow>;
      when(row0, row1, row2, row3, row4, row5, row6, row7, row8, row9)
        .apply_with_read_mask(
          read_mask,
#  ifdef RPC_LATENCY
          [ws_cap, init_time]
#  else
          [ws_cap]
#  endif
          (AcqType acq_row0,
           AcqType acq_row1,
           AcqType acq_row2,
           AcqType acq_row3,
           AcqType acq_row4,
           AcqType acq_row5,
           AcqType acq_row6,
           AcqType acq_row7,
           AcqType acq_row8,
           AcqType acq_row9) {
            uint8_t sum = 0;
            uint16_t write_set_l = ws_cap;
            int j;
            TXN(0);
            TXN(1);
            TXN(2);
            TXN(3);
            TXN(4);
            TXN(5);
            TXN(6);
            TXN(7);
            TXN(8);
            TXN(9);
            M_LOG_LATENCY();
          });
    }
    return sizeof(YCSBTransactionMarshalled);
#endif // RR_READ_COALESCE

#ifdef RR_MVCC
    // Approach B (MVCC): txm->rank[] carries the Bohm CC-layer predecessor
    // version per row. The true read-bypass MVCC (reads skip the scheduler to
    // read an old version) DEADLOCKS on the run-to-completion pipeline; the
    // deadlock-free path below acquires all rows so each read observes its
    // rank-th predecessor via acquisition ordering (validated in det_check).
    (void)txm->rank; // CC-layer ranks consumed via the extended log format
#endif

#ifdef RR_RW_LEASE
    // Approach C -- whole-transaction read-only fast-path: all-read txns acquire
    // every row read() so adjacent all-read txns overlap; any write falls through
    // to the baseline exclusive when(). read() keeps the per-cown ordering edge.
    if (ws_cap == 0)
    {
      using RoType = acquired_cown<const YCSBRow>;
#  ifdef RPC_LATENCY
      when(
        read(row0), read(row1), read(row2), read(row3), read(row4),
        read(row5), read(row6), read(row7), read(row8), read(row9))
        << [init_time]
#  else
      when(
        read(row0), read(row1), read(row2), read(row3), read(row4),
        read(row5), read(row6), read(row7), read(row8), read(row9))
        << []
#  endif
        (RoType acq_row0,
         RoType acq_row1,
         RoType acq_row2,
         RoType acq_row3,
         RoType acq_row4,
         RoType acq_row5,
         RoType acq_row6,
         RoType acq_row7,
         RoType acq_row8,
         RoType acq_row9) {
          uint8_t sum = 0;
          TXN_RO(0);
          TXN_RO(1);
          TXN_RO(2);
          TXN_RO(3);
          TXN_RO(4);
          TXN_RO(5);
          TXN_RO(6);
          TXN_RO(7);
          TXN_RO(8);
          TXN_RO(9);
          (void)sum;
          M_LOG_LATENCY();
        };
      return sizeof(YCSBTransactionMarshalled);
    }
#endif // RR_RW_LEASE

    using AcqType = acquired_cown<YCSBRow>;
#ifdef RPC_LATENCY
    when(row0, row1, row2, row3, row4, row5, row6, row7, row8, row9)
      << [ws_cap, init_time]
#else
    when(row0, row1, row2, row3, row4, row5, row6, row7, row8, row9) << [ws_cap]
#endif
      (AcqType acq_row0,
       AcqType acq_row1,
       AcqType acq_row2,
       AcqType acq_row3,
       AcqType acq_row4,
       AcqType acq_row5,
       AcqType acq_row6,
       AcqType acq_row7,
       AcqType acq_row8,
       AcqType acq_row9) {
        uint8_t sum = 0;
        uint16_t write_set_l = ws_cap;
        int j;
        TXN(0);
        TXN(1);
        TXN(2);
        TXN(3);
        TXN(4);
        TXN(5);
        TXN(6);
        TXN(7);
        TXN(8);
        TXN(9);
        M_LOG_LATENCY();
      };
    return sizeof(YCSBTransactionMarshalled);
  }
  YCSBTransaction(const YCSBTransaction&) = delete;
  YCSBTransaction& operator=(const YCSBTransaction&) = delete;
};

Index<YCSBRow>* YCSBTransaction::index;

int main(int argc, char** argv)
{
  if (argc != 6 || strcmp(argv[1], "-n") != 0)
  {
    fprintf(
      stderr,
      "Usage: ./program -n core_cnt"
      " <dispatcher_input_file> -i <inter_arrival>\n");
    return -1;
  }

  uint8_t core_cnt = atoi(argv[2]);
  uint8_t max_core = std::thread::hardware_concurrency();
  assert(1 < core_cnt && core_cnt <= max_core);

  // Create rows (cowns) with huge pages and via static allocation
  YCSBTransaction::index = new Index<YCSBRow>;
  uint64_t cown_prev_addr = 0;
  uint8_t* cown_arr_addr =
    static_cast<uint8_t*>(aligned_alloc_hpage(1024 * DB_SIZE));

  for (int i = 0; i < DB_SIZE; i++)
  {
    cown_ptr<YCSBRow> cown_r = make_cown_custom<YCSBRow>(
      reinterpret_cast<void*>(cown_arr_addr + (uint64_t)1024 * i));

    if (i > 0)
      assert((cown_r.get_base_addr() - cown_prev_addr) == 1024);
    cown_prev_addr = cown_r.get_base_addr();

    YCSBTransaction::index->insert_row(cown_r);
  }

  build_pipelines<YCSBTransaction>(core_cnt - 1, argv[3], argv[5]);
}
