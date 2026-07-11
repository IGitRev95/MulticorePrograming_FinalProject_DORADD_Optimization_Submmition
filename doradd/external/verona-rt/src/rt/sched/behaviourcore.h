// Copyright Microsoft and Project Verona Contributors.
// SPDX-License-Identifier: MIT
#pragma once

#include "../ds/stackarray.h"
#include "../object/object.h"
#include "cown.h"

#include <snmalloc/snmalloc.h>
#include <vector>

namespace verona::rt
{
  using namespace snmalloc;

#ifdef RR_READ_COALESCE
  // Chain / reader-group reference-count acquire/release for the read protocol.
  // These call the runtime's real Shared strong-refcount API (Cown::acquire /
  // Cown::release) -- as opposed to the no-op shared::release the baseline
  // Slot::release path uses. Their acquire/release are balanced per cown
  // (verified: chain ref taken by the chain head and dropped by the queue
  // tail; group ref taken by the first reader and dropped by the last reader).
  //
  // NOTE: in this DORADD fork the whole Shared strong-refcount subsystem is
  // compiled out (Shared::acquire/release are `#if 0` no-ops, so cowns are
  // never freed and every run needs --allow_leaks). These wrappers therefore
  // encode the correct discipline and become effective the moment that
  // subsystem is re-enabled; they do not themselves free anything today.
  static inline void rr_acq(Cown* c)
  {
    Cown::acquire(c);
  }
  static inline void rr_rel(Cown* c)
  {
    Cown::release(ThreadAlloc::get(), c);
  }
#endif

  constexpr uint32_t MEM_ARRAY_SIZE = 64*1024*16;
  constexpr uint32_t MEM_ARRAY_ELEM_SIZE = 896;
  constexpr uint32_t MEM_ARRAY_ELEM_COUNT = MEM_ARRAY_SIZE / MEM_ARRAY_ELEM_SIZE;

  class Request
  {
    Cown* _cown;

    static constexpr uintptr_t READ_FLAG = 1;

    Request(Cown* cown) : _cown(cown) {}

  public:
    Request() : _cown(nullptr) {}

    Cown* cown()
    {
      return (Cown*)((uintptr_t)_cown & ~READ_FLAG);
    }

    bool is_read()
    {
      return ((uintptr_t)_cown & READ_FLAG);
    }

    static Request write(Cown* cown)
    {
      return Request(cown);
    }

    static Request read(Cown* cown)
    {
      return Request((Cown*)((uintptr_t)cown | READ_FLAG));
    }
  };

  struct BehaviourCore;

#ifdef RR_READ_COALESCE
  /**
   * Read-aware Slot (approach A). Adapted from upstream verona-rt's
   * ReadRefCount-era read protocol onto DORADD's single-threaded-dispatch fork.
   *
   * The encoding packs flags into the low two bits of two pointer-sized words.
   * This requires every Slot AND every Cown to be at least 4-byte aligned; the
   * huge-page allocator in BehaviourCore::make() places the behaviour on an
   * 8-byte boundary under this flag to guarantee that.
   */
  struct Slot
  {
  private:
    // Bit 0: 2PL-ready (acquire phase complete).
    // Bit 1: this slot read-acquires its cown.
    // Remaining bits: cown pointer.
    std::atomic<uintptr_t> _cown;

    static constexpr uintptr_t COWN_2PL_READY_FLAG = 0x1;
    static constexpr uintptr_t COWN_READER_FLAG = 0x2;
    static constexpr uintptr_t COWN_POINTER_MASK =
      ~(COWN_2PL_READY_FLAG | COWN_READER_FLAG);

    // Bit 0: this (reader) slot is "read available" (behaviour scheduled, a
    //        following reader may proceed).
    // Bit 1: the next slot in the MCS queue is a reader.
    // Remaining bits: next slot pointer (Slot*) OR, when the next slot is a
    //        writer, the next BehaviourCore*.
    std::atomic<uintptr_t> status;

    static constexpr uintptr_t STATUS_SLOT_READ_AVAILABLE_FLAG = 0x1;
    static constexpr uintptr_t STATUS_NEXT_SLOT_READER_FLAG = 0x2;
    static constexpr uintptr_t STATUS_NEXT_SLOT_MASK =
      ~(STATUS_SLOT_READ_AVAILABLE_FLAG | STATUS_NEXT_SLOT_READER_FLAG);

    // Behaviour associated with this slot (set only for reader slots, so a
    // waking writer can resolve a whole chain of readers).
    std::atomic<BehaviourCore*> behaviour;

  public:
    Slot(Cown* c)
    {
      assert(((uintptr_t)c & ~COWN_POINTER_MASK) == 0);
      _cown.store((uintptr_t)c, std::memory_order_release);
      status.store(0, std::memory_order_release);
      behaviour.store(nullptr, std::memory_order_release);
    }

    Cown* cown()
    {
      return (Cown*)(_cown.load(std::memory_order_acquire) & COWN_POINTER_MASK);
    }

    bool is_read_only()
    {
      return (_cown.load(std::memory_order_acquire) & COWN_READER_FLAG) != 0;
    }

    void set_read_only()
    {
      _cown.store(
        _cown.load(std::memory_order_acquire) | COWN_READER_FLAG,
        std::memory_order_release);
    }

    bool is_wait_2pl()
    {
      return (_cown.load(std::memory_order_acquire) & COWN_2PL_READY_FLAG) == 0;
    }

    void set_ready()
    {
      _cown.store(
        _cown.load(std::memory_order_acquire) | COWN_2PL_READY_FLAG,
        std::memory_order_release);
    }

    bool is_next_slot_read_only()
    {
      return (status.load(std::memory_order_acquire) &
              STATUS_NEXT_SLOT_READER_FLAG) != 0;
    }

    Slot* next_slot()
    {
      return (Slot*)(status.load(std::memory_order_acquire) &
                     STATUS_NEXT_SLOT_MASK);
    }

    bool no_successor()
    {
      return (status.load(std::memory_order_acquire) & STATUS_NEXT_SLOT_MASK) ==
        0;
    }

    BehaviourCore* next_behaviour()
    {
      assert(!is_next_slot_read_only());
      return (BehaviourCore*)(status.load(std::memory_order_acquire) &
                              STATUS_NEXT_SLOT_MASK);
    }

    BehaviourCore* get_behaviour()
    {
      assert(is_read_only());
      return behaviour.load(std::memory_order_acquire);
    }

    void set_behaviour(BehaviourCore* b)
    {
      behaviour.store(b, std::memory_order_release);
    }

    // Mark reader slot read-available. Returns true iff a next reader was
    // linked before this transition (so it must be woken here).
    bool set_read_available_is_next_reader()
    {
      assert(is_read_only());
      uintptr_t old = status.fetch_add(
        STATUS_SLOT_READ_AVAILABLE_FLAG, std::memory_order_acq_rel);
      return (old & STATUS_NEXT_SLOT_READER_FLAG) != 0;
    }

    void set_read_available()
    {
      assert(is_read_only());
      status.store(STATUS_SLOT_READ_AVAILABLE_FLAG, std::memory_order_release);
    }

    // Link `n` as this slot's reader successor. Returns true iff the current
    // slot is a writer or a not-yet-available reader (so `n` stays blocked and
    // will be woken by this slot's release); false iff the current slot is an
    // already-available reader (so `n` may proceed immediately).
    bool set_next_slot_reader(Slot* n)
    {
      assert(((uintptr_t)n & ~STATUS_NEXT_SLOT_MASK) == 0);
      assert(no_successor());

      uintptr_t link = ((uintptr_t)n) | STATUS_NEXT_SLOT_READER_FLAG;

      if (!is_read_only())
      {
        status.store(link, std::memory_order_seq_cst);
        return true;
      }

      uintptr_t old = status.fetch_add(link, std::memory_order_seq_cst);
      return (old & STATUS_SLOT_READ_AVAILABLE_FLAG) == 0;
    }

    void set_next_slot_writer(BehaviourCore* b)
    {
      assert(((uintptr_t)b & ~STATUS_NEXT_SLOT_MASK) == 0);
      status.store(
        status.load(std::memory_order_acquire) | ((uintptr_t)b),
        std::memory_order_release);
    }

    void reset_status()
    {
      status.store(0, std::memory_order_release);
    }

    void wakeup_next_writer();
    void drop_read();
    void release();

    void reset()
    {
      status.store(0, std::memory_order_release);
      // Clear the 2PL-ready bit (keep reader bit + pointer).
      _cown.store(
        _cown.load(std::memory_order_acquire) & ~COWN_2PL_READY_FLAG,
        std::memory_order_release);
    }
  };
#else
  struct Slot
  {
    Cown* cown;
    /**
     * Possible vales:
     *   0 - Wait
     *   1 - Ready
     *   Behaviour* - Next write
     *
     * TODO Read-only When we extend to read-only we will need the following
     * additional state
     *   Slot* - Next Read
     *   2 - Ready and Read available
     */
    std::atomic<uintptr_t> status;

    Slot(Cown* cown) : cown(cown), status(0) {}

    bool is_ready()
    {
      return status.load(std::memory_order_acquire) == 1;
    }

    void set_ready()
    {
      status.store(1, std::memory_order_release);
    }

    bool is_wait()
    {
      return status.load(std::memory_order_relaxed) == 0;
    }

    bool is_behaviour()
    {
      return status.load(std::memory_order_relaxed) > 1;
    }

    BehaviourCore* get_behaviour()
    {
      return (BehaviourCore*)status.load(std::memory_order_acquire);
    }

    void set_behaviour(BehaviourCore* b)
    {
      status.store((uintptr_t)b, std::memory_order_release);
    }

    void release();

    void reset()
    {
      status.store(0, std::memory_order_release);
    }
  };
#endif

  /**
   * @brief This class implements the core logic for the `when` construct in the
   * runtime.
   *
   * It is based on the using the class MCS Queue Lock to build a dag of
   * behaviours.  Each cown can be seen as a lock, and each behaviour is
   * like a wait node in the queues for multiple cowns.
   *
   * Unlike, the MCS Queue Lock, we do not spin waiting for the behaviour
   * to be actionable, but instead the behaviour carries the code, that
   * can be scheduled when it has no predecessors in the dag.
   *
   * MCS Queue Lock paper:
   *   J. M. Mellor-Crummey and M. L. Scott. Algorithms for
   *   scalable synchronization on shared-memory
   *   multiprocessors. ACM TOCS, 9(1):21–65, Feb. 1991
   *
   * The class does not instiate the behaviour fully which is done by
   * the `Behaviour` class. This allows for code reuse with a notification
   * mechanism.
   */
  struct BehaviourCore
  {
    std::atomic<size_t> exec_count_down;
    size_t count;

    //static inline char mem_array[MEM_ARRAY_SIZE * MEM_ARRAY_ELEM_SIZE];
    static inline char* mem_array;
    static inline uint32_t mem_array_idx = 0;

    // Offset of the Work/Behaviour from the element base. Byte 0 of the element
    // is the free-list marker ('x' = in use, 'a' = free). Baseline places Work
    // at base+1; under RR_READ_COALESCE the read protocol packs flags into the
    // low bits of Slot pointers, so the behaviour (and hence its Slots) must be
    // 8-byte aligned -- place it at base+8 instead.
#ifdef RR_READ_COALESCE
    static constexpr uintptr_t FREE_MARK_OFFSET = 8;
#else
    static constexpr uintptr_t FREE_MARK_OFFSET = 1;
#endif

    /**
     * @brief Construct a new Behaviour object
     *
     * @param count - number of cowns to acquire
     *
     * Note that exec_count_down is initialised to count + 1. This is because
     * we use the additional count to protect against the behaviour being
     * completely executed, before we have finished setting Ready on all the
     * slots. Two phase locking needs to complete before we can execute the
     * behaviour.
     */
    BehaviourCore(size_t count) : exec_count_down(count + 1), count(count) {}

    Work* as_work()
    {
      return pointer_offset_signed<Work>(
        this, -static_cast<ptrdiff_t>(sizeof(Work)));
    }

    /**
     * @brief Given a pointer to a work object converts it to a
     * BehaviourCore pointer.
     *
     * This is inherently unsafe, and should only be used when it is known the
     * work object was constructed using `make`.
     */
    static BehaviourCore* from_work(Work* w)
    {
      return pointer_offset<BehaviourCore>(w, sizeof(Work));
    }

    /**
     * Remove `n` from the exec_count_down.
     *
     * Returns true if this call makes the count_down_zero
     */
    void resolve(size_t n = 1)
    {
      Logging::cout() << "Behaviour::resolve " << n << " for behaviour " << this
                      << Logging::endl;
      // Note that we don't actually perform the last decrement as it is not
      // required.
      if (
        (exec_count_down.load(std::memory_order_acquire) == n) ||
        (exec_count_down.fetch_sub(n) == n))
        Scheduler::schedule(as_work());
    }

    // TODO: When C++ 20 move to span.
    Slot* get_slots()
    {
      return pointer_offset<Slot>(this, sizeof(BehaviourCore));
    }

    template<typename T = void>
    T* get_body()
    {
      Slot* slots = pointer_offset<Slot>(this, sizeof(BehaviourCore));
      return pointer_offset<T>(slots, sizeof(Slot) * count);
    }

    /**
     * @brief Constructs a behaviour.  Leaves space for the closure.
     *
     * @param count - Number of slots to allocate, i.e. how many cowns to wait
     * for.
     * @param f - The function to execute once all the behaviours dependencies
     * are ready.
     * @param payload - The size of the payload to allocate.
     * @return BehaviourCore* - the pointer to the behaviour object.
     */
    static BehaviourCore* make(size_t count, void (*f)(Work*), size_t payload)
    {
      // Manual memory layout of the behaviour structure.
      //   | Work | Behaviour | Slot ... Slot | Body |
      size_t size =
        sizeof(Work) + sizeof(BehaviourCore) + (sizeof(Slot) * count) + payload;
      //void* base = ThreadAlloc::get().alloc(size);
     
      if (mem_array == nullptr) 
      {
        size_t arr_sz = MEM_ARRAY_SIZE * MEM_ARRAY_ELEM_SIZE;
        if (posix_memalign(reinterpret_cast<void**>(&mem_array), 
          1 << 21, // HUGE_PAGE - 2MB
          arr_sz) != 0)
          std::cout << "failed to alloc hugepage\n" << std::endl;

        madvise(mem_array, arr_sz, MADV_HUGEPAGE);
        memset(mem_array, 0, arr_sz);
      }

#if 0
      void* base = &mem_array[mem_array_idx++ * MEM_ARRAY_ELEM_SIZE];
      if (mem_array_idx >= MEM_ARRAY_ELEM_COUNT)
        mem_array_idx = 0;
#endif

      // find unused entry
      char* base;
      do {
        base = &mem_array[mem_array_idx++ * MEM_ARRAY_ELEM_SIZE];
        if (mem_array_idx >= MEM_ARRAY_ELEM_COUNT)
          mem_array_idx = 0;
      } while (*base == 'x');

      *base = 'x';

      Work* work =
        new (reinterpret_cast<void*>(base + FREE_MARK_OFFSET)) Work(f);
      //work->next_in_queue.store(nullptr, std::memory_order_relaxed);
      //std::atomic_thread_fence(std::memory_order_seq_cst);

      void* base_behaviour = from_work(work);
      BehaviourCore* behaviour = new (base_behaviour) BehaviourCore(count);

      // These assertions are basically checking that we won't break any
      // alignment assumptions on Be.  If we add some actual alignment, then
      // this can be improved.
      static_assert(
        sizeof(Slot) % sizeof(void*) == 0,
        "Slot size must be a multiple of pointer size");
      static_assert(
        sizeof(BehaviourCore) % sizeof(void*) == 0,
        "Behaviour size must be a multiple of pointer size");
      static_assert(
        sizeof(Work) % sizeof(void*) == 0,
        "Work size must be a multiple of pointer size");

      return behaviour;
    }

    /**
     * @brief Schedule a behaviour for execution.
     *
     * @tparam transfer - NoTransfer or YesTransfer - NoTransfer means
     * any cowns that are scheduled will need a reference count added to them.
     * YesTransfer means that the caller is transfering a reference count to
     * each of the cowns, so the schedule should remove a count if it is not
     * required.
     * @param body  The behaviour to schedule.
     *
     * @note
     *
     * To correctly implement the happens before order, we need to ensure that
     * one when cannot overtake another:
     *
     *   when (a, b, d) { B1 } || when (a, c, d) { B2 }
     *
     * Where we assume the underlying acquisition order is alphabetical.
     *
     * Let us assume B1 exchanges on `a` first, then we need to ensure that
     * B2 cannot acquire `d` before B1 as this would lead to a cycle.
     *
     * To achieve this we effectively do two phase locking.
     *
     * The first (acquire) phase performs exchange on each cown in same
     * global assumed order.  It can only move onto the next cown once the
     * previous behaviour on that cown specifies it has completed its scheduling
     * by marking itself ready, `set_ready`.
     *
     * The second (release) phase is simply making each slot ready, so that
     * subsequent behaviours can continue scheduling.
     *
     * Returning to our example earlier, if B1 exchanges on `a` first, then
     * B2 will have to wait for B1 to perform all its exchanges, and mark the
     * appropriate slot ready in phase two. Hence, it is not possible for any
     * number of behaviours to form a cycle.
     *
     *
     * Invariant: If the cown is part of a chain, then the scheduler holds an RC
     * on the cown. This means the first behaviour to access a cown will need to
     * perform an acquire. When the execution of a chain completes, then the
     * scheduler will release the RC.
     */
#ifdef RR_READ_COALESCE
    /**
     * Reconcile the reference count on `cown` given `transfer_count` references
     * already provided by the caller and `required` references now needed.
     */
    static void
    acquire_n(Cown* cown, size_t transfer_count, size_t required)
    {
      if (transfer_count == required)
        return;
      if (transfer_count > required)
      {
        for (size_t j = 0; j < transfer_count - required; j++)
          rr_rel(cown);
        return;
      }
      for (size_t j = 0; j < required - transfer_count; j++)
        rr_acq(cown);
    }
#endif

    template<TransferOwnership transfer = NoTransfer>
    static void schedule(BehaviourCore* body)
    {
      Logging::cout() << "BehaviourCore::schedule " << body << Logging::endl;
      auto count = body->count;
      auto slots = body->get_slots();

#ifdef RR_READ_COALESCE
      // Read-aware 2PL. DORADD dispatches single-threaded, so each schedule()
      // completes before the next begins; the predecessor is therefore always
      // 2PL-ready by the time a successor links onto it (the is_wait_2pl spin
      // below is kept only as a safety net).
      size_t ec = 1;

      // First phase - Acquire phase.
      for (size_t i = 0; i < count; i++)
      {
        Slot* curr = &slots[i];
        Cown* cown = curr->cown();
        size_t transfer_count = (transfer == YesTransfer) ? 1 : 0;

        curr->reset_status();
        if (curr->is_read_only())
          curr->set_behaviour(body);
        yield();

        Slot* prev = cown->last_slot.exchange(curr, std::memory_order_acq_rel);
        yield();

        if (prev == nullptr)
        {
          if (curr->is_read_only())
          {
            bool first_reader = cown->read_ref_count.add_read();
            curr->set_read_available();
            ec++;
            // chain reference + (group reference if first reader)
            acquire_n(cown, transfer_count, 1 + (first_reader ? 1 : 0));
            continue;
          }

          acquire_n(cown, transfer_count, 1); // chain reference
          if (cown->read_ref_count.try_write())
          {
            ec++;
            continue;
          }
          // Readers still draining; park behind them.
          cown->next_writer = body;
          continue;
        }

        // Someone already holds the chain reference; drop any transferred ref.
        acquire_n(cown, transfer_count, 0);

        while (prev->is_wait_2pl())
        {
          Systematic::yield_until([prev]() { return !prev->is_wait_2pl(); });
          Aal::pause();
        }

        if (curr->is_read_only())
        {
          if (prev->set_next_slot_reader(curr))
          {
            // Behind a writer or a not-yet-available reader: stay blocked; the
            // predecessor's release (or reader-chain wake) will resolve us.
            continue;
          }
          bool first_reader = cown->read_ref_count.add_read();
          curr->set_read_available();
          ec++;
          if (first_reader)
            rr_acq(cown); // group reference
          continue;
        }

        // Writer waiting behind prev.
        prev->set_next_slot_writer(body);
        yield();
      }

      // Second phase - mark all slots 2PL-ready.
      for (size_t i = 0; i < count; i++)
      {
        if (slots[i].is_wait_2pl())
          slots[i].set_ready();
      }

      yield();
      body->resolve(ec);
#else
      // Really want a dynamically sized stack allocation here.
      StackArray<size_t> indexes(count);
      for (size_t i = 0; i < count; i++)
      {
        indexes[i] = i;
        slots[i].set_ready();
      }

      auto compare = [slots](const size_t i, const size_t j) {
#  ifdef USE_SYSTEMATIC_TESTING
        return slots[i].cown->id() > slots[j].cown->id();
#  else
        return slots[i].cown > slots[j].cown;
#  endif
      };

#  if 0
      if (count > 1)
        std::sort(indexes.get(), indexes.get() + count, compare);
#  endif
      (void)compare;

      // Execution count - we will remove at least
      // one from the execution count on finishing phase 2 of the
      // 2PL. This ensures that the behaviour cannot be
      // deallocated until we finish phase 2.
      size_t ec = 1;

      // First phase - Acquire phase.
      for (size_t i = 0; i < count; i++)
      {
        auto cown = slots[indexes[i]].cown;
#  if 0
        auto prev = cown->last_slot.exchange(
          &slots[indexes[i]], std::memory_order_acq_rel);
#  endif
        auto prev = cown->last_slot.load(std::memory_order_acquire);

        if (prev == nullptr)
        {
          cown->last_slot.store(&slots[indexes[i]], std::memory_order_release);
        }
        else
        {
          prev =
            cown->last_slot.exchange(&slots[indexes[i]], std::memory_order_acq_rel);
        }

        yield();

        if (prev == nullptr)
        {
          Logging::cout() << "Acquired cown: " << cown << " for behaviour "
                          << body << Logging::endl;
          ec++;
          if (transfer == NoTransfer)
          {
            yield();
            Cown::acquire(cown);
          }
          continue;
        }

        Logging::cout() << "Waiting for cown: " << cown << " from slot " << prev
                        << " for behaviour " << body << Logging::endl;

        yield();
#  if 0
        while (prev->is_wait())
        {
          // Wait for the previous behaviour to finish adding to first phase.
          Aal::pause();
          Systematic::yield_until([prev]() { return !prev->is_wait(); });
        }
#  endif
        if (transfer == YesTransfer)
        {
          Cown::release(ThreadAlloc::get(), cown);
        }

        yield();
        prev->set_behaviour(body);
        yield();
      }

      // Second phase - Release phase.
      Logging::cout() << "Release phase for behaviour " << body
                      << Logging::endl;
      yield();
      body->resolve(ec);
#endif
    }

    /**
     * @brief Release all slots in the behaviour.
     *
     * This is should be called when the behaviour has executed.
     */
    void release_all()
    {
      auto slots = get_slots();
      // Behaviour is done, we can resolve successors.
      for (size_t i = 0; i < count; i++)
      {
        slots[i].release();
      }
    }

    /**
     * Reset the behaviour to look like it has never been scheduled.
     */
    void reset()
    {
      // Reset status on slots.
      for (size_t i = 0; i < count; i++)
      {
        get_slots()[i].reset();
      }

      exec_count_down = count + 1;
    }
  };

#ifdef RR_READ_COALESCE
  inline void Slot::wakeup_next_writer()
  {
    auto w = cown()->next_writer.load();
    if (w == nullptr)
    {
      while (cown()->next_writer.load() == nullptr)
      {
        Systematic::yield_until(
          [this]() { return cown()->next_writer.load() != nullptr; });
        Aal::pause();
      }
      w = cown()->next_writer.load();
    }

    yield();
    cown()->next_writer = nullptr;
    w->resolve();
  }

  inline void Slot::drop_read()
  {
    assert(is_read_only());

    auto st = cown()->read_ref_count.release_read();
    if (st != ReadRefCount::NOT_LAST)
    {
      if (st == ReadRefCount::LAST_READER_WAITING_WRITER)
      {
        yield();
        wakeup_next_writer();
      }
      // Last reader: release the reader-group reference count.
      rr_rel(cown());
    }
  }

  inline void Slot::release()
  {
    assert(!is_wait_2pl());

    if (no_successor())
    {
      Slot* slot_addr = this;
      if (cown()->last_slot.compare_exchange_strong(
            slot_addr, nullptr, std::memory_order_acq_rel))
      {
        yield();
        if (is_read_only())
          drop_read();
        // No successor: release the chain reference count.
        rr_rel(cown());
        return;
      }

      // A successor is being linked; wait until it is visible.
      while (no_successor())
      {
        Systematic::yield_until([this]() { return !no_successor(); });
        Aal::pause();
      }
    }

    if (is_read_only())
    {
      if (!is_next_slot_read_only())
      {
        // The next slot is a writer. Only the last reader of the group will
        // observe try_write() == true; it hands the cown to the writer.
        yield();
        if (cown()->read_ref_count.try_write())
          next_behaviour()->resolve();
        else
          cown()->next_writer = next_behaviour();
      }
      drop_read();
      return;
    }

    // This slot is a writer.
    if (!is_next_slot_read_only())
    {
      // Next is a writer: wake it directly.
      next_behaviour()->resolve();
      return;
    }

    // Next is a chain of readers: wake all of them.
    std::vector<Slot*> reader_queue;
    bool first_reader = cown()->read_ref_count.add_read();
    (void)first_reader;
    assert(first_reader);
    rr_acq(cown()); // group reference for the reader chain
    yield();

    Slot* curr = next_slot();
    while (true)
    {
      reader_queue.push_back(curr);
      if (!curr->set_read_available_is_next_reader())
        break;
      yield();
      curr = curr->next_slot();
    }

    // First reader already counted above; add the remainder.
    cown()->read_ref_count.add_read(reader_queue.size() - 1);
    yield();

    for (auto reader : reader_queue)
    {
      reader->get_behaviour()->resolve();
      yield();
    }
  }
#else
  inline void Slot::release()
  {
    assert(!is_wait());

    if (is_ready())
    {
      yield();
      auto slot_addr = this;
      // Attempt to CAS cown to null.
      if (cown->last_slot.compare_exchange_strong(
            slot_addr, nullptr, std::memory_order_acq_rel))
      {
        yield();
        Logging::cout() << "No more work for cown " << cown << Logging::endl;
        // Success, no successor, release scheduler threads reference count.
        shared::release(ThreadAlloc::get(), cown);
        return;
      }

      yield();

      // If we failed, then the another thread is extending the chain
      while (is_ready())
      {
        Systematic::yield_until([this]() { return !is_ready(); });
        Aal::pause();
      }
    }

    assert(is_behaviour());
    // Wake up the next behaviour.
    yield();
    get_behaviour()->resolve();
    yield();
  }
#endif
} // namespace verona::rt
