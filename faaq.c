#include "faaq.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <threads.h>

// ----------------------------------------------------------------------------
// Tunables (all overridable on the command line; fuzz builds shrink them)
// ----------------------------------------------------------------------------

// Per-thread cache of per-queue state (MRU order). A thread that interleaves
// operations on more queues than this evicts and re-attaches (correct, slower).
#ifndef FAAQ_TLS_SLOTS
#    define FAAQ_TLS_SLOTS 4
#endif

// Reclaimed nodes are kept per thread for reuse instead of being freed.
#ifndef FAAQ_NODE_CACHE_CAPACITY
#    define FAAQ_NODE_CACHE_CAPACITY 256
#endif

// Bounded waits for a slow peer (iterations). Bounded keeps every operation
// lock-free: after the bound, an enqueuer links its own node and a dequeuer
// poisons the slot / reports empty. 0 disables waiting (fuzz builds).
#ifndef FAAQ_SPIN_NEXT
#    define FAAQ_SPIN_NEXT 1024
#endif
#ifndef FAAQ_SPIN_ITEM
#    define FAAQ_SPIN_ITEM 1200
#endif

// Speculative claim. A dequeue normally loads deqidx to check for emptiness and
// then fetch-adds it; under contention each of the two touches misses on the
// same line, because other dequeuers steal it in between. When the last enqidx
// this thread saw lies more than this many indices beyond its own last claim,
// producer-claimed items provably lie ahead and the dequeue claims with the
// fetch-add alone. An overshoot (other dequeuers took all the slack) shows up
// as an empty slot, is poisoned at once, and the next attempt takes the checked
// path. 0 disables.
#ifndef FAAQ_SPEC_CLAIM
#    define FAAQ_SPEC_CLAIM 16
#endif

static_assert(FAAQ_TLS_SLOTS >= 1, "need at least one slot");
static_assert(FAA_BUFFER_SIZE < UINT32_MAX / 2, "FAA_BUFFER_SIZE must fit in uint32_t");

#if defined(__has_c_attribute)
#    if __has_c_attribute(gnu::zero_call_used_regs) && !defined(__clang__)
#        define FAAQ_NO_ZERO_REGS [[gnu::zero_call_used_regs("skip")]]
#    else
#        define FAAQ_NO_ZERO_REGS
#    endif
#    if __has_c_attribute(gnu::hot)
#        define FAAQ_HOT [[gnu::hot]]
#    else
#        define FAAQ_HOT __attribute__((hot))
#    endif
#    if __has_c_attribute(gnu::noinline)
#        define FAAQ_NOINLINE [[gnu::noinline]]
#    else
#        define FAAQ_NOINLINE __attribute__((noinline))
#    endif
#    if __has_c_attribute(gnu::cold)
#        define FAAQ_COLD [[gnu::cold]]
#    else
#        define FAAQ_COLD __attribute__((cold))
#    endif
#    if __has_c_attribute(gnu::destructor)
#        define FAAQ_DTOR [[gnu::destructor]]
#    else
#        define FAAQ_DTOR __attribute__((destructor))
#    endif
#else
#    define FAAQ_NO_ZERO_REGS
#    define FAAQ_HOT      __attribute__((hot))
#    define FAAQ_NOINLINE __attribute__((noinline))
#    define FAAQ_COLD     __attribute__((cold))
#    define FAAQ_DTOR     __attribute__((destructor))
#endif

// ----------------------------------------------------------------------------
// Helpers
// ----------------------------------------------------------------------------

static inline void cpu_relax(void)
{
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#endif
}

// Waiting for an enqueuer to store its item: it may have been preempted, so
// back off exponentially.
static inline void backoff(int spin)
{
    int const n = (spin < 64) ? 1 : (spin < 256) ? 2 : (spin < 512) ? 4 : 8;
    for (int p = 0; p < n; p++) {
        cpu_relax();
    }
}

// Waiting for a peer to link the next node: that lands within a microsecond,
// so poll quickly; a long backoff here stalls every overflowing peer.
static inline void backoff_link(int spin)
{
    cpu_relax();
    if (spin >= 64) {
        cpu_relax();
    }
}

/*
 * Always returns 0, but neither the compiler nor the core can know that: the
 * result carries a data dependency on p.
 *
 * Why the hot paths route the cached node pointer through it: a locked
 * read-modify-write needs its cache line in the modified state, and the core
 * requests the line as soon as the address is known, while the instruction
 * itself cannot execute before every older memory access has completed (a
 * locked instruction is a full barrier). With the node pointer cached in
 * thread-local storage the address is known at once, so the request goes out
 * while the previous operation's slot access is still in flight; under
 * contention the line arrives, is stolen by another thread's fetch-add, and has
 * to be fetched again when the instruction finally executes. Measured on a
 * 16-core Zen 5 at 8 threads: 1.5 demand fills per fetch-add instead of 1, and
 * the wasted transfers slow every other thread's fetch-add as well.
 *
 * Each operation therefore ends by storing dep from its last memory result
 * (the CAS's old value or the loaded item), and the next operation ORs dep
 * into the node pointer before the fetch-add. The address, and with it the
 * request, now depends on the previous access having completed, and the
 * fetch-add executes as soon as the line arrives. A fence in front of the
 * fetch-add does the opposite (the address is ready even longer before the
 * instruction) and measures slower. Cost: two ALU instructions and one
 * thread-local store per operation, 4 to 5 percent single-threaded; gain: 40
 * percent at 8 threads.
 */
static inline uintptr_t faaq_dep(void const* p)
{
    uintptr_t d = (uintptr_t)p;
#if defined(__x86_64__)
    __asm__("andq $0, %0" : "+r"(d));
#elif defined(__aarch64__)
    __asm__("and %0, %0, xzr" : "+r"(d));
#else
    d = 0; // no dependency on this target; still correct
#endif
    return d;
}

// A dequeuer that gives up waiting for a slow enqueuer poisons the slot with
// this address so the enqueuer's CAS fails and it claims a fresh index. A
// private static object can never equal a caller's item.
alignas(64) static unsigned char faaq_taken_storage[64];
#define TAKEN ((void*)faaq_taken_storage)

// aligned_alloc requires the size to be a multiple of the alignment.
#define ALIGNED_SIZE(sz) (((sz) + FAA_ALIGNMENT - 1) & ~(FAA_ALIGNMENT - 1))

// ----------------------------------------------------------------------------
// Per-thread state
// ----------------------------------------------------------------------------

typedef struct
{
    uint64_t        qid;            // 0 = free
    Node_t*         last_head;
    Node_t*         last_tail;
    uintptr_t       dep;            // always 0; see faaq_dep()
    uint32_t        enq_seen;       // lower bound of last_head->enqidx seen on this node
    uint32_t        deq_last;       // last index claimed on last_head (speculation)
    uint32_t        last_empty_deq; // last deqidx that observed empty on last_head
    uint8_t         enq_paced;      // 1 if dedicated producer observed multi-producer contention
    hazptr_holder_t head_holder;    // protects last_head while it is non-null
    hazptr_holder_t tail_holder;    // protects last_tail while it is non-null
    hazptr_holder_t swap_holder;    // scratch holder for fence-free node transition handoff
} faaq_slot_t;

typedef struct
{
    alignas(64) faaq_slot_t slots[FAAQ_TLS_SLOTS]; // slots[0] = most recently used
    Node_t* nodes[FAAQ_NODE_CACHE_CAPACITY > 0 ? FAAQ_NODE_CACHE_CAPACITY : 1];
    int     node_count;
    bool    alloc_used; // thread has allocated queue nodes (not a pure consumer)
    bool    registered; // tss destructor armed
    bool    exiting;    // destructor ran: reclaim frees instead of caching
} faaq_tls_t;

// Executables get the local-exec TLS model (one %fs-relative instruction) by
// default; build a shared library with -ftls-model=initial-exec if the extra
// __tls_get_addr call matters there.
static thread_local faaq_tls_t faaq_tls;

static _Atomic(uint64_t) faaq_next_id = 1;

// --- Node cache & wait-free O(1) cross-thread ring ---
//
// In dedicated producer/consumer workloads (pc), consumers retire every node
// while producers allocate every node, so a purely thread-local cache misses
// 100% of the time on producers and thrashes cross-thread malloc/free.
// Reclaimers pre-zero items[] off the enqueue_full critical path and publish
// excess nodes into cache-line-isolated ring slots (nullptr <-> node, immune
// to ABA); producers pop warm zeroed nodes in O(1) before falling back to
// aligned_alloc. Disabled completely when FAAQ_NODE_CACHE_CAPACITY == 0 so
// ASan fuzz builds exercise immediate free() on every retirement.

#if FAAQ_NODE_CACHE_CAPACITY > 0
#    define FAAQ_GLOBAL_POOL_SIZE 128u
#    define FAAQ_TLS_LOCAL_MAX    (FAAQ_NODE_CACHE_CAPACITY < 8 ? FAAQ_NODE_CACHE_CAPACITY : 8)

typedef struct
{
    alignas(64) _Atomic(Node_t*) ptr;
} faaq_pool_slot_t;

static faaq_pool_slot_t            faaq_global_pool[FAAQ_GLOBAL_POOL_SIZE];
alignas(64) static _Atomic(size_t) faaq_global_push_idx;
alignas(64) static _Atomic(size_t) faaq_global_pop_idx;
#endif

// HP reclamation callback: the node is unreachable and unprotected.
static void node_reclaim(hazptr_obj_t* obj)
{
    if (!obj) {
        return;
    }
    Node_t* node = (Node_t*)obj;
#if FAAQ_NODE_CACHE_CAPACITY > 0
    faaq_tls_t* t = &faaq_tls;
    if (!t->exiting) {
        memset((void*)node->items, 0, sizeof(node->items));
        if (t->registered && t->alloc_used && t->node_count < FAAQ_TLS_LOCAL_MAX) {
            t->nodes[t->node_count++] = node;
            return;
        }
        size_t const base =
            atomic_fetch_add_explicit(&faaq_global_push_idx, 1, memory_order_relaxed);
        for (size_t probe = 0; probe < 2; probe++) {
            size_t const idx      = (base + probe) & (FAAQ_GLOBAL_POOL_SIZE - 1u);
            Node_t*      expected = nullptr;
            if (atomic_compare_exchange_strong_explicit(&faaq_global_pool[idx].ptr,
                                                        &expected,
                                                        node,
                                                        memory_order_release,
                                                        memory_order_relaxed)) {
                return;
            }
        }
        if (t->registered && t->node_count < FAAQ_NODE_CACHE_CAPACITY) {
            t->nodes[t->node_count++] = node;
            return;
        }
    }
#endif
    free(node);
}

// Returns nullptr on allocation failure.
static Node_t* node_new(void* initial_item)
{
    Node_t* node   = nullptr;
    bool    zeroed = false;
#if FAAQ_NODE_CACHE_CAPACITY > 0
    faaq_tls_t* t = &faaq_tls;
    if (initial_item != nullptr) {
        t->alloc_used = true;
    }
    if (t->node_count > 0) {
        node   = t->nodes[--t->node_count];
        zeroed = true;
    } else {
        size_t pop  = atomic_load_explicit(&faaq_global_pop_idx, memory_order_relaxed);
        size_t push = atomic_load_explicit(&faaq_global_push_idx, memory_order_acquire);
        if (push - pop > FAAQ_GLOBAL_POOL_SIZE && pop < push) {
            size_t const min_pop = push - FAAQ_GLOBAL_POOL_SIZE;
            atomic_compare_exchange_weak_explicit(&faaq_global_pop_idx,
                                                  &pop,
                                                  min_pop,
                                                  memory_order_relaxed,
                                                  memory_order_relaxed);
        }
        for (int attempt = 0; attempt < 4 && pop < push; attempt++) {
            if (atomic_compare_exchange_weak_explicit(&faaq_global_pop_idx,
                                                      &pop,
                                                      pop + 1,
                                                      memory_order_relaxed,
                                                      memory_order_relaxed)) {
                node = atomic_exchange_explicit(&faaq_global_pool[pop & (FAAQ_GLOBAL_POOL_SIZE - 1u)].ptr,
                                                nullptr,
                                                memory_order_acquire);
                if (node != nullptr) {
                    zeroed = true;
                    break;
                }
                pop  = atomic_load_explicit(&faaq_global_pop_idx, memory_order_relaxed);
                push = atomic_load_explicit(&faaq_global_push_idx, memory_order_acquire);
            }
        }
    }
#endif
    if (node == nullptr) {
        node = aligned_alloc(FAA_ALIGNMENT, ALIGNED_SIZE(sizeof(Node_t)));
        if (!node) {
            return nullptr;
        }
    }

    node->hp_base = (hazptr_obj_t){};
    atomic_store_explicit(&node->deqidx, 0, memory_order_relaxed);
    atomic_store_explicit(&node->next, nullptr, memory_order_relaxed);

    size_t start_idx = 0;
    if (initial_item != nullptr) {
        atomic_store_explicit(&node->enqidx, 1, memory_order_relaxed);
        atomic_store_explicit(&node->items[0], initial_item, memory_order_relaxed);
        start_idx = 1;
    } else {
        atomic_store_explicit(&node->enqidx, 0, memory_order_relaxed);
    }
    if (!zeroed && start_idx < FAA_BUFFER_SIZE) {
        memset((void*)&node->items[start_idx],
               0,
               (FAA_BUFFER_SIZE - start_idx) * sizeof(node->items[0]));
    }
    return node;
}

// --- Thread exit ---

static tss_t        faaq_tss_key;
static _Atomic(int) faaq_tss_state; // 0 = key not created, 1 = creating, 2 = ready

static void slot_release(faaq_slot_t* s)
{
    // Destroying a holder resets its hazard pointer first, so last_head/last_tail
    // stop being protected exactly when we stop dereferencing them.
    hazptr_holder_destroy(&s->head_holder);
    hazptr_holder_destroy(&s->tail_holder);
    hazptr_holder_destroy(&s->swap_holder);
    s->last_head = nullptr;
    s->last_tail = nullptr;
    s->qid       = 0;
}

static void faaq_tss_dtor(void* p)
{
    faaq_tls_t* t = p;
    for (int i = 0; i < FAAQ_TLS_SLOTS; i++) {
        if (t->slots[i].qid != 0) {
            slot_release(&t->slots[i]);
        }
    }
    // Returns this thread's HP records to the domain and hands its retired
    // nodes over; reclamation may push nodes into our cache, so flush it after.
    hazptr_thread_exit();
    t->exiting = true;
    for (int i = 0; i < t->node_count; i++) {
        free(t->nodes[i]);
    }
    t->node_count = 0;
    t->alloc_used = false;
    t->registered = false;
}

FAAQ_DTOR static void faaq_process_dtor(void)
{
    faaq_tls_t* t = &faaq_tls;
    for (int i = 0; i < FAAQ_TLS_SLOTS; i++) {
        if (t->slots[i].qid != 0) {
            slot_release(&t->slots[i]);
        }
    }
    t->exiting = true;
    hazptr_cleanup();
#if FAAQ_NODE_CACHE_CAPACITY > 0
    for (size_t i = 0; i < FAAQ_GLOBAL_POOL_SIZE; i++) {
        Node_t* n =
            atomic_exchange_explicit(&faaq_global_pool[i].ptr, nullptr, memory_order_acquire);
        if (n != nullptr) {
            free(n);
        }
    }
    for (int i = 0; i < t->node_count; i++) {
        free(t->nodes[i]);
    }
    t->node_count = 0;
#endif
}

// call_once() would do, but glibc implements it through an internal
// pthread_once that ThreadSanitizer cannot see; a two-phase atomic gives the
// same guarantee and keeps TSan builds clean.
static void faaq_tss_key_once(void)
{
    if (atomic_load_explicit(&faaq_tss_state, memory_order_acquire) == 2) {
        return;
    }
    int expected = 0;
    if (atomic_compare_exchange_strong_explicit(
            &faaq_tss_state, &expected, 1, memory_order_acq_rel, memory_order_acquire)) {
        if (tss_create(&faaq_tss_key, faaq_tss_dtor) != thrd_success) {
            fprintf(stderr, "C23 FAAQueue Fatal Error: tss_create failed.\n");
            abort();
        }
        atomic_store_explicit(&faaq_tss_state, 2, memory_order_release);
        return;
    }
    while (atomic_load_explicit(&faaq_tss_state, memory_order_acquire) != 2) {
        thrd_yield();
    }
}

static void faaq_register_thread(faaq_tls_t* t)
{
    if (t->registered) {
        return;
    }
    faaq_tss_key_once();
    if (tss_set(faaq_tss_key, t) != thrd_success) {
        fprintf(stderr, "C23 FAAQueue Fatal Error: tss_set failed.\n");
        abort();
    }
    t->registered = true;
    t->exiting    = false;
}

// --- Slot lookup ---

FAAQ_NOINLINE FAAQ_COLD static void slot_lookup_slow(FAAArrayQueue_t const* q)
{
    faaq_tls_t*    t     = &faaq_tls;
    faaq_slot_t*   slots = t->slots;
    uint64_t const id    = q->id;

    // Hit in a colder slot: move it to the front.
    for (int i = 1; i < FAAQ_TLS_SLOTS; i++) {
        if (slots[i].qid == id) {
            faaq_slot_t const hit = slots[i];
            memmove(&slots[1], &slots[0], (size_t)i * sizeof(faaq_slot_t));
            slots[0] = hit;
            return;
        }
    }

    // Miss: take the first free slot, else evict the least recently used one.
    faaq_register_thread(t);
    int victim = FAAQ_TLS_SLOTS - 1;
    for (int i = 0; i < FAAQ_TLS_SLOTS; i++) {
        if (slots[i].qid == 0) {
            victim = i;
            break;
        }
    }
    if (slots[victim].qid != 0) {
        slot_release(&slots[victim]);
    }
    if (victim > 0) {
        memmove(&slots[1], &slots[0], (size_t)victim * sizeof(faaq_slot_t));
    }

    faaq_slot_t* s = &slots[0];
    *s             = (faaq_slot_t){.qid = id, .last_empty_deq = UINT32_MAX};
    hazptr_holder_init(&s->head_holder);
    hazptr_holder_init(&s->tail_holder);
    hazptr_holder_init(&s->swap_holder);
}

// Hot path: one thread-local compare (slot_attached). The state a tid used to
// select lives in the thread instead of in the queue. Afterwards slots[0] is
// the attached queue's entry, so the operations address it as a constant
// thread-local (an %fs-relative operand, no base register kept live). A miss
// goes through a tail-calling helper so the hot paths contain no call and
// therefore no stack adjustment at all.
static inline bool slot_attached(FAAArrayQueue_t const* q)
{
    return __builtin_expect(faaq_tls.slots[0].qid == q->id, 1);
}

FAAQ_NOINLINE FAAQ_COLD static void enqueue_miss(FAAArrayQueue_t* q, void* item)
{
    slot_lookup_slow(q);
    faa_queue_enqueue(q, item);
}

FAAQ_NOINLINE FAAQ_COLD static void* dequeue_miss(FAAArrayQueue_t* q)
{
    slot_lookup_slow(q);
    return faa_queue_dequeue(q);
}

// ----------------------------------------------------------------------------
// Public API
// ----------------------------------------------------------------------------

FAAArrayQueue_t* faa_queue_create(void)
{
    FAAArrayQueue_t* q = aligned_alloc(FAA_ALIGNMENT, ALIGNED_SIZE(sizeof(FAAArrayQueue_t)));
    if (!q) {
        return nullptr;
    }
    Node_t* sentinel = node_new(nullptr);
    if (!sentinel) {
        free(q);
        return nullptr;
    }
    q->id = atomic_fetch_add_explicit(&faaq_next_id, 1, memory_order_relaxed);
    atomic_init(&q->head, sentinel);
    atomic_init(&q->tail, sentinel);
    return q;
}

void faa_queue_destroy(FAAArrayQueue_t* q, void (*free_payload)(void*))
{
    if (!q) {
        return;
    }

    void* item;
    while ((item = faa_queue_dequeue(q)) != nullptr) {
        if (free_payload) {
            free_payload(item);
        }
    }

    // Drop this thread's cached protection of q's nodes. Other threads' cached
    // entries for q are inert (the id never matches again) and are evicted or
    // released at thread exit; until then each pins at most two node addresses.
    faaq_tls_t* t = &faaq_tls;
    for (int i = 0; i < FAAQ_TLS_SLOTS; i++) {
        if (t->slots[i].qid == q->id) {
            slot_release(&t->slots[i]);
        }
    }

    // Quiescent: after draining, the chain is the single last node.
    Node_t* n = atomic_load_explicit(&q->head, memory_order_relaxed);
    while (n) {
        Node_t* next = atomic_load_explicit(&n->next, memory_order_relaxed);
        node_reclaim(&n->hp_base);
        n = next;
    }

    // Reclaim what draining retired (and any older backlog).
    hazptr_cleanup();

    free(q);
}

/*
 * Memory-order notes (both operations).
 *
 * enqidx/deqidx fetch-adds and the empty-check loads are seq_cst: the
 * linearizability argument of FAA queues ("a dequeue that observes deqidx >=
 * enqidx and next == nullptr saw an empty queue") needs a single total order
 * over the index claims of *both* counters. On x86-64 this costs nothing
 * (lock xadd is already a full barrier; seq_cst loads are plain movs). Item
 * slots and the next/head/tail links use release/acquire pairs, which is all
 * their single-location publication needs.
 */

/*
 * The slow paths of both operations are kept out of line and end by
 * re-entering the operation (a tail call the compiler turns into a jump, so no
 * stack grows). Breaking direct self-recursion via enqueue_retry lets -flto
 * inline the fast enqueue entry while keeping faa_queue_dequeue frame-free.
 */

FAAQ_NOINLINE FAAQ_COLD static void enqueue_reattach(FAAArrayQueue_t* q, void* item)
{
    faaq_slot_t* const s = &faaq_tls.slots[0];
    Node_t*            ltail;
    HAZPTR_PROTECT(ltail, &s->tail_holder, &q->tail);
    s->last_tail = ltail;
    s->enq_paced = 0;
    faa_queue_enqueue(q, item);
}

// The cached node is full: link a new node carrying the item, or follow the
// successor another enqueuer linked, then retry.
FAAQ_NOINLINE static void
enqueue_full(FAAArrayQueue_t* q, void* item, Node_t* ltail, size_t idx)
{
    faaq_slot_t* const s = &faaq_tls.slots[0];

    Node_t* lnext = atomic_load_explicit(&ltail->next, memory_order_acquire);

    if (lnext == nullptr && idx > FAA_BUFFER_SIZE) {
        // Another enqueuer overflowed first and is linking a node: wait briefly
        // rather than allocate a node that will lose the CAS.
        for (int spin = 0; spin < FAAQ_SPIN_NEXT && lnext == nullptr; spin++) {
            backoff_link(spin);
            lnext = atomic_load_explicit(&ltail->next, memory_order_acquire);
        }
    }

    if (lnext == nullptr) {
        Node_t* new_node = node_new(item);
        if (!new_node) {
            perror("C23 FAAQueue Fatal Error: Failed to allocate Node_t");
            abort();
        }
        // Pre-protect new_node in swap_holder before publication: the seq_cst CAS
        // on ltail->next happens-before any peer can observe, unlink, or retire it.
        hazptr_reset(&s->swap_holder, &new_node->hp_base);
        Node_t* expected_next = nullptr;
        if (atomic_compare_exchange_strong_explicit(&ltail->next,
                                                    &expected_next,
                                                    new_node,
                                                    memory_order_seq_cst,
                                                    memory_order_acquire)) {
            Node_t* expected_tail = ltail;
            atomic_compare_exchange_strong_explicit(
                &q->tail, &expected_tail, new_node, memory_order_release, memory_order_relaxed);
            if (s->last_head == nullptr &&
                (idx > FAA_BUFFER_SIZE ||
                 atomic_load_explicit(&ltail->enqidx, memory_order_relaxed) >
                     FAA_BUFFER_SIZE + 1u)) {
                s->enq_paced = 1;
            }
            hazptr_reset(&s->tail_holder, nullptr);
            hazptr_holder_t const tmp = s->tail_holder;
            s->tail_holder            = s->swap_holder;
            s->swap_holder            = tmp;
            s->last_tail              = new_node;
            return;
        }
        hazptr_reset(&s->swap_holder, nullptr);
        node_reclaim(&new_node->hp_base); // never published
        lnext = expected_next;
    }

    if (s->last_head == nullptr) {
        s->enq_paced = 1;
    }
    // Help advance the tail, but only if it still points here: a CAS that would
    // fail still takes the line exclusive, and every overflowing enqueuer gets
    // here at once.
    if (atomic_load_explicit(&q->tail, memory_order_relaxed) == ltail) {
        Node_t* expected_tail = ltail;
        atomic_compare_exchange_strong_explicit(
            &q->tail, &expected_tail, lnext, memory_order_release, memory_order_relaxed);
    }
#if defined(__GNUC__) || defined(__clang__)
    __builtin_prefetch(lnext, 1, 3);
#endif
    Node_t* new_tail;
    HAZPTR_PROTECT(new_tail, &s->tail_holder, &q->tail);
    s->last_tail = new_tail;
    faa_queue_enqueue(q, item);
}

FAAQ_NOINLINE FAAQ_COLD static void enqueue_retry(FAAArrayQueue_t* q, void* item)
{
    faa_queue_enqueue(q, item);
}

FAAQ_HOT FAAQ_NO_ZERO_REGS void faa_queue_enqueue(FAAArrayQueue_t* q, void* item)
{
    if (__builtin_expect(item == nullptr || item == TAKEN, 0)) {
        return;
    }
    if (!slot_attached(q)) {
        enqueue_miss(q, item);
        return;
    }
    faaq_slot_t* const s = &faaq_tls.slots[0];
#if defined(__x86_64__)
    // Contended dedicated producers (enq_paced) may execute an external RMW
    // (e.g. an in-flight throttle) between calls. Dispatch-serializing before
    // loading s->last_tail delays &ltail->enqidx address generation until older
    // RMWs retire, preventing premature RFOs with zero cost on 1t, pc/2t, sym, or mix.
    if (__builtin_expect(s->enq_paced, 0)) {
        __asm__ volatile("lfence" ::: "memory");
    }
#endif
    Node_t* const ltail = (Node_t*)((uintptr_t)s->last_tail | s->dep); // see faaq_dep()
    if (__builtin_expect(ltail == nullptr, 0)) {
        enqueue_reattach(q, item);
        return;
    }

    size_t const idx = atomic_fetch_add_explicit(&ltail->enqidx, 1, memory_order_seq_cst);
    if (__builtin_expect(idx >= FAA_BUFFER_SIZE, 0)) {
        enqueue_full(q, item, ltail, idx);
        return;
    }

    size_t const physical_idx = (idx * FAA_STRIDE) & (FAA_BUFFER_SIZE - 1);
    void*        expected     = nullptr;
    if (__builtin_expect(
            atomic_compare_exchange_strong_explicit(&ltail->items[physical_idx],
                                                    &expected,
                                                    item,
                                                    memory_order_release,
                                                    memory_order_relaxed),
            1)) {
        // ltail stays cached (and protected) for the next call.
        if (ltail == s->last_head) {
            uint32_t const next_enq = (uint32_t)(idx + 1);
            if (next_enq > s->enq_seen) {
                s->enq_seen = next_enq;
            }
        }
        s->dep = faaq_dep(expected);
        return;
    }
    // A dequeuer gave up on this slot and poisoned it: claim a new index.
    enqueue_retry(q, item);
}

FAAQ_NOINLINE FAAQ_COLD static void* dequeue_reattach(FAAArrayQueue_t* q)
{
    faaq_slot_t* const s = &faaq_tls.slots[0];
    Node_t*            lhead;
    HAZPTR_PROTECT(lhead, &s->head_holder, &q->head);
    s->last_head      = lhead;
    s->enq_seen       = 0;
    s->deq_last       = 0;
    s->last_empty_deq = UINT32_MAX;
    s->enq_paced      = 0;
    return faa_queue_dequeue(q);
}

// The cached node is drained: move to the successor and retry, or report empty.
FAAQ_NOINLINE static void* dequeue_drained(FAAArrayQueue_t* q, Node_t* lhead)
{
    faaq_slot_t* const s = &faaq_tls.slots[0];

    Node_t* lnext = atomic_load_explicit(&lhead->next, memory_order_acquire);
    if (lnext == nullptr) {
        // Only an enqueuer that overflowed this node will link a successor.
        for (int spin = 0; spin < FAAQ_SPIN_NEXT && lnext == nullptr; spin++) {
            if (atomic_load_explicit(&lhead->enqidx, memory_order_seq_cst) <= FAA_BUFFER_SIZE) {
                break;
            }
            backoff_link(spin);
            lnext = atomic_load_explicit(&lhead->next, memory_order_acquire);
        }
        if (lnext == nullptr) {
            // lhead is the last node: the queue is empty. Keep it cached.
            return nullptr;
        }
    }

    // Keep tail >= head, then try to advance head. Each CAS runs only if the
    // pointer still needs it: a CAS that would fail still takes the line
    // exclusive, and every dequeuer that drained this node gets here at once.
    if (atomic_load_explicit(&q->tail, memory_order_relaxed) == lhead) {
        Node_t* expected_tail = lhead;
        atomic_compare_exchange_strong_explicit(
            &q->tail, &expected_tail, lnext, memory_order_release, memory_order_relaxed);
    }
    if (atomic_load_explicit(&q->head, memory_order_relaxed) == lhead) {
        // Pre-protect lnext in swap_holder before unlinking lhead: winning the
        // seq_cst CAS on q->head happens-before any peer can advance q->head
        // past lnext and retire lnext.
        hazptr_reset(&s->swap_holder, &lnext->hp_base);
        Node_t* expected_head = lhead;
        if (atomic_compare_exchange_strong_explicit(
                &q->head, &expected_head, lnext, memory_order_seq_cst, memory_order_relaxed)) {
#if defined(__GNUC__) || defined(__clang__)
            __builtin_prefetch(lnext, 0, 3);
#endif
            hazptr_reset(&s->head_holder, nullptr);
            hazptr_holder_t const tmp = s->head_holder;
            s->head_holder            = s->swap_holder;
            s->swap_holder            = tmp;
            s->last_head              = lnext;
            s->enq_seen               = (lnext == s->last_tail) ? 1u : 0u;
            s->deq_last               = 0;
            s->last_empty_deq         = UINT32_MAX;
            hazptr_retire(&lhead->hp_base, node_reclaim);
            return faa_queue_dequeue(q);
        }
        hazptr_reset(&s->swap_holder, nullptr);
    }

    Node_t* new_head;
    HAZPTR_PROTECT(new_head, &s->head_holder, &q->head);
    s->last_head      = new_head;
    s->enq_seen       = 0;
    s->deq_last       = 0;
    s->last_empty_deq = UINT32_MAX;
    return faa_queue_dequeue(q);
}

// The index is ours but its slot is still empty: the enqueuer that claimed it
// has not stored yet, or peers beat us to the available items and nobody has
// claimed this index for an enqueue yet.
FAAQ_NOINLINE static void*
dequeue_wait(FAAArrayQueue_t* q, Node_t* lhead, size_t idx, size_t physical_idx)
{
    faaq_slot_t* const s    = &faaq_tls.slots[0];
    void*              item = nullptr;

    size_t const enq_now = atomic_load_explicit(&lhead->enqidx, memory_order_seq_cst);
    s->enq_seen          = (uint32_t)(enq_now > FAA_BUFFER_SIZE ? FAA_BUFFER_SIZE : enq_now);
    if (idx >= enq_now) {
        // Nobody has claimed this index for an enqueue: poison it at once so a
        // later enqueue retries elsewhere, rather than stalling on a phantom peer.
        item = atomic_exchange_explicit(&lhead->items[physical_idx], TAKEN, memory_order_acquire);
        if (item != nullptr) {
            s->dep = faaq_dep(item);
            return item;
        }
        return faa_queue_dequeue(q);
    }

    for (int spin = 0; spin < FAAQ_SPIN_ITEM && item == nullptr; spin++) {
        backoff(spin);
        item = atomic_load_explicit(&lhead->items[physical_idx], memory_order_acquire);
    }
    if (item == nullptr) {
        // Poison the slot: either we get the item that just landed, or the
        // enqueuer's CAS fails and it retries with a new index. An exchange
        // returns the old value, so it is never TAKEN.
        item = atomic_exchange_explicit(&lhead->items[physical_idx], TAKEN, memory_order_acquire);
    }
    if (item != nullptr) {
        s->dep = faaq_dep(item);
        return item;
    }
    return faa_queue_dequeue(q);
}

// Repeated empty-poll / dedicated-consumer path kept out of line so
// faa_queue_dequeue stays compact and frame-free.
// - If items[phys(deq)] is already populated, probes future item slots in
//   Shared cache state to advance s->enq_seen and re-enable FAAQ_SPEC_CLAIM
//   without invalidating the producers' Modified lhead->enqidx cache line, then
//   claims via wait-free fetch_add.
// - If items[phys(deq)] is empty, spins briefly in Shared state and claims a
//   newly arrived item via CAS so multiple parked consumers do not overshoot
//   enqidx and poison slots. Always validates deq >= enq && next == nullptr in
//   seq_cst order before returning nullptr.
FAAQ_NO_ZERO_REGS FAAQ_NOINLINE static void*
dequeue_empty_poll(FAAArrayQueue_t* q, Node_t* lhead, size_t deq)
{
    faaq_slot_t* const s = &faaq_tls.slots[0];
#if FAAQ_SPIN_ITEM > 0
    for (int retry = 0; retry < 2; retry++)
#endif
    {
        size_t const phys = (deq * FAA_STRIDE) & (FAA_BUFFER_SIZE - 1);
        void*        peek = atomic_load_explicit(&lhead->items[phys], memory_order_acquire);
        if (peek != nullptr && peek != TAKEN) {
            uint32_t new_seen   = (uint32_t)(deq + 1);
            size_t const step2  = (FAAQ_SPEC_CLAIM > 0) ? (size_t)(2 * FAAQ_SPEC_CLAIM) : 32u;
            size_t const ahead2 = deq + step2;
            if (ahead2 < FAA_BUFFER_SIZE) {
                void* const p2 = atomic_load_explicit(
                    &lhead->items[(ahead2 * FAA_STRIDE) & (FAA_BUFFER_SIZE - 1)],
                    memory_order_acquire);
                if (p2 != nullptr && p2 != TAKEN) {
                    new_seen = (uint32_t)(ahead2 + 1);
                } else {
                    size_t const ahead1 = deq + 8u;
                    if (ahead1 < FAA_BUFFER_SIZE) {
                        void* const p1 = atomic_load_explicit(
                            &lhead->items[(ahead1 * FAA_STRIDE) & (FAA_BUFFER_SIZE - 1)],
                            memory_order_acquire);
                        if (p1 != nullptr && p1 != TAKEN) {
                            new_seen = (uint32_t)(ahead1 + 1);
                        }
                    }
                }
            }
            if (new_seen > s->enq_seen) {
                s->enq_seen = new_seen;
            }
            goto claim_faa;
        }
#if FAAQ_SPIN_ITEM > 0
        if (peek == nullptr) {
            for (int spin = 0; spin < 24; spin++) {
                cpu_relax();
                peek = atomic_load_explicit(&lhead->items[phys], memory_order_acquire);
                if (peek != nullptr) {
                    if (peek != TAKEN) {
                        size_t expected_deq = deq;
                        if (atomic_compare_exchange_strong_explicit(&lhead->deqidx,
                                                                    &expected_deq,
                                                                    deq + 1,
                                                                    memory_order_seq_cst,
                                                                    memory_order_seq_cst)) {
                            uint32_t const next_deq = (uint32_t)(deq + 1);
                            if (next_deq > s->enq_seen) {
                                s->enq_seen = next_deq;
                            }
                            s->deq_last = (uint32_t)deq;
                            s->dep      = faaq_dep(peek);
                            return peek;
                        }
                        deq = expected_deq;
                        if (deq >= FAA_BUFFER_SIZE) {
                            return dequeue_drained(q, lhead);
                        }
                        goto next_retry;
                    }
                    break;
                }
                if ((spin & 3) == 3 &&
                    atomic_load_explicit(&lhead->deqidx, memory_order_seq_cst) != deq) {
                    return faa_queue_dequeue(q);
                }
            }
        }
        break;
    next_retry:;
#endif
    }

    size_t const enq = atomic_load_explicit(&lhead->enqidx, memory_order_seq_cst);
    s->enq_seen      = (uint32_t)(enq > FAA_BUFFER_SIZE ? FAA_BUFFER_SIZE : enq);
    if (deq >= enq && atomic_load_explicit(&lhead->next, memory_order_acquire) == nullptr) {
        s->last_empty_deq = (uint32_t)deq;
        return nullptr;
    }

claim_faa:;
    size_t const idx = atomic_fetch_add_explicit(&lhead->deqidx, 1, memory_order_seq_cst);
    if (__builtin_expect(idx >= FAA_BUFFER_SIZE, 0)) {
        return dequeue_drained(q, lhead);
    }
    s->deq_last = (uint32_t)idx;

    size_t const physical_idx = (idx * FAA_STRIDE) & (FAA_BUFFER_SIZE - 1);
    void* const  item = atomic_load_explicit(&lhead->items[physical_idx], memory_order_acquire);
    if (__builtin_expect(item == nullptr, 0)) {
        return dequeue_wait(q, lhead, idx, physical_idx);
    }
    s->dep = faaq_dep(item);
    return item;
}

// Cold/infrequent enq_seen refresh & empty check outlined so faa_queue_dequeue
// stays tiny enough for cross-TU -flto inlining.
FAAQ_NO_ZERO_REGS FAAQ_NOINLINE static void*
dequeue_check_empty(FAAArrayQueue_t* q, Node_t* lhead, size_t deq)
{
    if (__builtin_expect(deq >= FAA_BUFFER_SIZE, 0)) {
        return dequeue_drained(q, lhead);
    }
    faaq_slot_t* const s = &faaq_tls.slots[0];
    if (deq == (size_t)s->last_empty_deq || (s->last_tail == nullptr && s->enq_seen > 0)) {
        return dequeue_empty_poll(q, lhead, deq);
    }

    size_t const enq = atomic_load_explicit(&lhead->enqidx, memory_order_seq_cst);
    s->enq_seen      = (uint32_t)(enq > FAA_BUFFER_SIZE ? FAA_BUFFER_SIZE : enq);
    if (deq >= enq && atomic_load_explicit(&lhead->next, memory_order_acquire) == nullptr) {
        s->last_empty_deq = (uint32_t)deq;
        return nullptr;
    }

    size_t const idx = atomic_fetch_add_explicit(&lhead->deqidx, 1, memory_order_seq_cst);
    if (__builtin_expect(idx >= FAA_BUFFER_SIZE, 0)) {
        return dequeue_drained(q, lhead);
    }
    s->deq_last = (uint32_t)idx;

    size_t const physical_idx = (idx * FAA_STRIDE) & (FAA_BUFFER_SIZE - 1);
    void* const  item = atomic_load_explicit(&lhead->items[physical_idx], memory_order_acquire);
    if (__builtin_expect(item == nullptr, 0)) {
        return dequeue_wait(q, lhead, idx, physical_idx);
    }
    s->dep = faaq_dep(item);
    return item;
}

FAAQ_HOT FAAQ_NO_ZERO_REGS void* faa_queue_dequeue(FAAArrayQueue_t* q)
{
    if (!slot_attached(q)) {
        return dequeue_miss(q);
    }
    faaq_slot_t* const s     = &faaq_tls.slots[0];
    Node_t* const      lhead = (Node_t*)((uintptr_t)s->last_head | s->dep); // see faaq_dep()
    if (__builtin_expect(lhead == nullptr, 0)) {
        return dequeue_reattach(q);
    }

#if FAAQ_SPEC_CLAIM > 0
    if (s->enq_seen <= s->deq_last + (uint32_t)FAAQ_SPEC_CLAIM)
#endif
    {
        size_t const deq = atomic_load_explicit(&lhead->deqidx, memory_order_seq_cst);
        if (__builtin_expect(deq >= (size_t)s->enq_seen, 0)) {
            return dequeue_check_empty(q, lhead, deq);
        }
    }

    size_t const idx = atomic_fetch_add_explicit(&lhead->deqidx, 1, memory_order_seq_cst);
    if (__builtin_expect(idx >= FAA_BUFFER_SIZE, 0)) {
        return dequeue_drained(q, lhead);
    }
    s->deq_last = (uint32_t)idx;

    size_t const physical_idx = (idx * FAA_STRIDE) & (FAA_BUFFER_SIZE - 1);
    void* const  item = atomic_load_explicit(&lhead->items[physical_idx], memory_order_acquire);
    if (__builtin_expect(item == nullptr, 0)) {
        return dequeue_wait(q, lhead, idx, physical_idx);
    }
    s->dep = faaq_dep(item);
    return item;
}
