// Eir runtime: tagged values, per-process heaps, green processes, mailboxes.
//
// Design notes
// ------------
// * A process is a native ucontext with its own stack and its own bump-arena
//   heap. There is no shared mutable heap between processes.
// * Messages are deep-copied into the receiver's heap, exactly like Erlang.
//   Values are immutable, so a copy is observationally identical.
// * Scheduling is reduction based: generated functions call eir_tick() on
//   entry. After a budget the process is requeued on the global run queue.
// * A receive is selective. The generated predicate is called for each
//   message; a non-matching message stays in the mailbox.
// * No moving GC yet: process heaps are freed when the process object dies.
//   The object layout below is GC-friendly (8-byte header, fixed offsets).

#define _XOPEN_SOURCE 700

#include <sys/mman.h>
#include <unistd.h>
#include <ucontext.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <condition_variable>
#include <csetjmp>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

extern "C" uint64_t eirApplyClosure(uint64_t fn, uint64_t* args,
                                    uint32_t arity);
extern "C" void eirRaise(const char* message) __attribute__((noreturn));
void checkPendingExit();

namespace {

using Value = uint64_t;

constexpr uint64_t kTagMask = 0x7;
constexpr uint64_t kTagPtr = 0;
constexpr uint64_t kTagInt = 1;
constexpr uint64_t kTagAtom = 2;
constexpr uint64_t kTagPid = 3;
constexpr uint64_t kTagSpecial = 4;
constexpr uint64_t kNil = 4;  // (0 << 3) | kTagSpecial

constexpr int64_t kMinSmallInt = -(1LL << 60);
constexpr int64_t kMaxSmallInt = (1LL << 60) - 1;

enum AtomId : uint32_t {
  kAtomTrue = 0,
  kAtomFalse = 1,
  kAtomOk = 2,
  kAtomError = 3,
  kAtomUndefined = 4,
  kAtomExit = 5,
  kAtomNormal = 6,
  kAtomNoproc = 7,
  kAtomTrapExit = 8,
  kAtomKill = 9,
};

enum ObjType : uint32_t {
  kObjTuple = 1,
  kObjCons = 2,
  kObjClosure = 3,
  kObjFloat = 4,
  kObjBinary = 5,
};

constexpr uint32_t kMarkBit = 1u << 31;
constexpr uint32_t kObjFree = 0;

struct ObjHeader {
  uint32_t type;
  uint32_t arity;
};

struct ConsObj {
  ObjHeader hdr;
  Value head;
  Value tail;
};

struct ClosureObj {
  ObjHeader hdr;
  void* thunk;
  Value env;
};

struct FloatObj {
  ObjHeader hdr;
  double value;
};

struct Process;
struct Scheduler;

thread_local Process* tls_proc = nullptr;
thread_local Scheduler* tls_sched = nullptr;

// ---------------------------------------------------------------------------
// Heap
// ---------------------------------------------------------------------------

struct HeapChunk {
  std::unique_ptr<uint8_t[]> data;
  size_t capacity = 0;
  size_t used = 0;
};

// A bump arena with precise mark-sweep free lists. Not thread-safe by itself;
// Heap wraps it with a lock. Objects never move, so raw pointers are stable.
class Arena {
 public:
  Arena() = default;
  Arena(const Arena&) = delete;
  Arena& operator=(const Arena&) = delete;
  Arena(Arena&&) = default;
  Arena& operator=(Arena&&) = default;

  void* alloc(size_t bytes) {
    bytes = (bytes + 7) & ~static_cast<size_t>(7);
    bytesSinceGc += bytes;

    auto freeIt = freeLists.find(bytes);
    if (freeIt != freeLists.end() && freeIt->second) {
      void* block = freeIt->second;
      freeIt->second = *reinterpret_cast<void**>(
          static_cast<uint8_t*>(block) + sizeof(ObjHeader));
      return block;
    }

    if (chunks.empty() ||
        chunks.back().capacity - chunks.back().used < bytes) {
      size_t capacity = std::max<size_t>(kChunkSize, bytes);
      chunks.push_back(HeapChunk{std::make_unique<uint8_t[]>(capacity),
                                 capacity, 0});
    }
    HeapChunk& chunk = chunks.back();
    void* result = chunk.data.get() + chunk.used;
    chunk.used += bytes;
    return result;
  }

  size_t bytesSinceLastGc() const { return bytesSinceGc; }
  void resetBytesSinceGc() { bytesSinceGc = 0; }

  size_t capacityBytesUnlocked() const {
    size_t total = 0;
    for (const HeapChunk& chunk : chunks) total += chunk.capacity;
    return total;
  }

  // Called by the GC while the Heap lock is held.
  std::vector<HeapChunk>& chunksUnlocked() { return chunks; }
  std::unordered_map<size_t, void*>& freeListsUnlocked() { return freeLists; }

 private:
  static constexpr size_t kChunkSize = 64 * 1024;
  std::vector<HeapChunk> chunks;
  std::unordered_map<size_t, void*> freeLists;
  size_t bytesSinceGc = 0;
};

class Heap {
 public:
  Heap() = default;
  Heap(const Heap&) = delete;
  Heap& operator=(const Heap&) = delete;

  // Recursive: a message copy holds this lock while calling alloc(), and GC
  // holds it while marking/sweeping the whole heap.
  std::unique_lock<std::recursive_mutex> lock() {
    return std::unique_lock<std::recursive_mutex>(mu_);
  }

  void* alloc(size_t bytes) {
    auto guard = lock();
    return arena_.alloc(bytes);
  }

  size_t bytesSinceLastGc() const {
    std::lock_guard<std::recursive_mutex> guard(mu_);
    return arena_.bytesSinceLastGc();
  }

  // Caller must hold lock().
  Arena& arenaUnlocked() { return arena_; }

 private:
  mutable std::recursive_mutex mu_;
  Arena arena_;
};

// ---------------------------------------------------------------------------
// Processes and scheduler
// ---------------------------------------------------------------------------

enum ProcState : int {
  kRunnable = 0,
  kRunning = 1,
  kBlocked = 2,
  kDone = 3,
};

// One generated function activation. `slots` points to a stack array of
// pointers to i64 root slots; all of them are updated by a moving GC.
struct RootFrame {
  Value** slots = nullptr;
  uint64_t count = 0;
};

struct Process : std::enable_shared_from_this<Process> {
  uint64_t id = 0;
  std::atomic<int> state{kRunnable};
  ucontext_t ctx;
  void* stackMap = nullptr;
  size_t stackMapSize = 0;

  Heap heap;
  std::vector<RootFrame> roots;
  uint64_t gcThreshold = 1 << 20;
  uint64_t gcCount = 0;

  std::mutex mailboxMu;
  std::deque<Value> mailbox;

  // Held by the scheduler while the process is actually executing on a CPU.
  // This closes the race between "I am about to swap out" and "a sender woke
  // me up and another scheduler picked me".
  std::mutex runMu;

  std::jmp_buf jump;
  std::string crash;
  bool failed = false;
  bool terminationSet = false;
  bool isMain = false;
  Value (*rawEntry)() = nullptr;
  Value closureEntry = 0;

  // Links are protected by g_linksMu, not a per-process lock, so linking and
  // exit propagation have one consistent order.
  std::unordered_set<uint64_t> links;
  std::atomic<bool> trapExit{false};
  std::atomic<bool> pendingExit{false};
  Value pendingExitReason = 0;
  Value exitReason = 0;

  int fuel = 10000;

  ~Process() {
    if (stackMap) {
      munmap(stackMap, stackMapSize);
    }
  }

  void setupStack() {
    constexpr size_t kStackSize = 1024 * 1024;
    long pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize <= 0) pageSize = 4096;
    stackMapSize = kStackSize + static_cast<size_t>(pageSize);
    stackMap = mmap(nullptr, stackMapSize, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (stackMap == MAP_FAILED) {
      std::perror("eir: mmap");
      std::abort();
    }
    mprotect(stackMap, static_cast<size_t>(pageSize), PROT_NONE);

    if (getcontext(&ctx) != 0) {
      std::perror("eir: getcontext");
      std::abort();
    }
    ctx.uc_stack.ss_sp = static_cast<uint8_t*>(stackMap) + pageSize;
    ctx.uc_stack.ss_size = kStackSize;
    ctx.uc_link = nullptr;
    makecontext(&ctx, reinterpret_cast<void (*)()>(processTrampoline), 0);
  }

  static void processTrampoline();
};

struct Scheduler {
  ucontext_t ctx;
  int id = 0;
  // Processes woken by code running on this scheduler. Only the scheduler
  // thread touches this deque, so no lock is needed.
  std::deque<std::shared_ptr<Process>> deferred;
};

std::mutex g_queueMu;
std::condition_variable g_queueCv;
std::deque<std::shared_ptr<Process>> g_ready;
std::atomic<bool> g_stopping{false};

std::mutex g_registryMu;
std::unordered_map<uint64_t, std::shared_ptr<Process>> g_registry;
std::atomic<uint64_t> g_nextPid{1};

// Protects every Process::links set. Lock order: g_linksMu -> g_registryMu.
std::mutex g_linksMu;

std::mutex g_mainMu;
std::condition_variable g_mainCv;
bool g_mainDone = false;
int g_exitCode = 0;

std::mutex g_logMu;
std::vector<std::string> g_atoms;
std::vector<std::string> g_programArgs;

// Stable exported-function table. Slots are writable globals in generated
// code; remote calls load them atomically, which is the hot-reload seam.
struct ExportRecord {
  std::string module;
  std::string function;
  int32_t arity = 0;
  void** slot = nullptr;
};
std::mutex g_exportMu;
std::map<std::tuple<std::string, std::string, int32_t>, ExportRecord> g_exports;

inline bool isPtr(Value v) { return (v & kTagMask) == kTagPtr; }
inline bool isInt(Value v) { return (v & kTagMask) == kTagInt; }
inline bool isAtom(Value v) { return (v & kTagMask) == kTagAtom; }
inline bool isPid(Value v) { return (v & kTagMask) == kTagPid; }
inline bool isSpecial(Value v) { return (v & kTagMask) == kTagSpecial; }

inline Value makeInt(int64_t v) {
  return (static_cast<uint64_t>(v) << 3) | kTagInt;
}
inline int64_t intValue(Value v) {
  return static_cast<int64_t>(v) >> 3;
}
inline Value makeAtom(uint32_t id) {
  return (static_cast<uint64_t>(id) << 3) | kTagAtom;
}
inline Value makePid(uint64_t id) {
  return (id << 3) | kTagPid;
}
inline uint64_t pidValue(Value v) { return v >> 3; }

Value atomTrue() { return makeAtom(kAtomTrue); }
Value atomFalse() { return makeAtom(kAtomFalse); }
Value atomOk() { return makeAtom(kAtomOk); }
Value atomNormal() { return makeAtom(kAtomNormal); }
Value atomNoproc() { return makeAtom(kAtomNoproc); }
Value atomExit() { return makeAtom(kAtomExit); }
Value atomTrapExit() { return makeAtom(kAtomTrapExit); }
Value boolean(bool b) { return b ? atomTrue() : atomFalse(); }

[[noreturn]] void runtimeAbort(const char* msg) {
  std::fprintf(stderr, "eir: %s\n", msg);
  std::abort();
}

void enqueueGlobal(std::shared_ptr<Process> p) {
  {
    std::lock_guard<std::mutex> lock(g_queueMu);
    if (g_stopping.load(std::memory_order_relaxed)) return;
    g_ready.push_back(std::move(p));
  }
  g_queueCv.notify_one();
}

void enqueueReady(std::shared_ptr<Process> p) {
  if (g_stopping.load(std::memory_order_relaxed)) return;
  // Keep message-passing ping-pong on one scheduler. Spawned processes go
  // through enqueueGlobal() so they can use all cores.
  if (tls_sched && tls_sched->deferred.size() < 64) {
    tls_sched->deferred.push_back(std::move(p));
    return;
  }
  enqueueGlobal(std::move(p));
}

[[noreturn]] void eirRaiseImpl(const std::string& message);
void deliverExit(Process* from, std::shared_ptr<Process> to, Value reason);

void finishProcess(Process* p) {
  std::vector<std::shared_ptr<Process>> peers;
  {
    std::lock_guard<std::mutex> linksLock(g_linksMu);
    {
      std::lock_guard<std::mutex> registryLock(g_registryMu);
      for (uint64_t peerId : p->links) {
        auto it = g_registry.find(peerId);
        if (it != g_registry.end()) {
          peers.push_back(it->second);
          it->second->links.erase(p->id);
        }
      }
    }
    p->links.clear();
  }
  for (const auto& peer : peers) {
    deliverExit(p, peer, p->exitReason);
  }

  {
    std::lock_guard<std::mutex> lock(g_registryMu);
    g_registry.erase(p->id);
  }
  if (p->isMain) {
    std::lock_guard<std::mutex> lock(g_mainMu);
    if (p->failed) {
      std::lock_guard<std::mutex> logLock(g_logMu);
      std::fprintf(stderr, "** exception: %s\n", p->crash.c_str());
      g_exitCode = 1;
    } else {
      g_exitCode = 0;
    }
    g_mainDone = true;
    g_mainCv.notify_all();
  } else if (p->failed) {
    std::lock_guard<std::mutex> lock(g_logMu);
    std::fprintf(stderr, "** process <%llu> crashed: %s\n",
                 static_cast<unsigned long long>(p->id), p->crash.c_str());
  }
}

void Process::processTrampoline() {
  Process* p = tls_proc;
  if (setjmp(p->jump) == 0) {
    if (p->rawEntry) {
      (void)p->rawEntry();
    } else {
      (void)eirApplyClosure(p->closureEntry, nullptr, 0);
    }
    // A linked exit may have arrived while we were in the last function.
    checkPendingExit();
    p->failed = false;
    p->exitReason = atomNormal();
  } else if (!p->terminationSet) {
    p->failed = true;
    p->exitReason = makeAtom(kAtomError);
    if (p->crash.empty()) p->crash = "unexpected process termination";
  }
  p->state.store(kDone);
  finishProcess(p);
  swapcontext(&p->ctx, &tls_sched->ctx);
  std::abort();  // trampoline must never resume after exit
}

// ---------------------------------------------------------------------------
// Object allocation and copying
// ---------------------------------------------------------------------------

size_t tupleBytes(uint32_t arity) {
  // Minimum 16 bytes so a freed object can store a free-list next pointer at
  // offset 8, even for the empty tuple.
  return std::max<size_t>(16, sizeof(ObjHeader) + arity * sizeof(Value));
}

size_t binaryBytes(uint32_t length) {
  size_t bytes = std::max<size_t>(16, sizeof(ObjHeader) + length);
  return (bytes + 7) & ~static_cast<size_t>(7);
}

ObjHeader* allocRaw(Process* p, size_t bytes) {
  return static_cast<ObjHeader*>(p->heap.alloc(bytes));
}

Value allocTuple(Process* p, uint32_t arity) {
  ObjHeader* obj = allocRaw(p, tupleBytes(arity));
  obj->type = kObjTuple;
  obj->arity = arity;
  return reinterpret_cast<Value>(obj);
}

Value allocCons(Process* p, Value head, Value tail) {
  ConsObj* obj = reinterpret_cast<ConsObj*>(allocRaw(p, sizeof(ConsObj)));
  obj->hdr.type = kObjCons;
  obj->hdr.arity = 0;
  obj->head = head;
  obj->tail = tail;
  return reinterpret_cast<Value>(obj);
}

Value allocClosure(Process* p, void* thunk, uint32_t arity, Value env) {
  ClosureObj* obj = reinterpret_cast<ClosureObj*>(allocRaw(p, sizeof(ClosureObj)));
  obj->hdr.type = kObjClosure;
  obj->hdr.arity = arity;
  obj->thunk = thunk;
  obj->env = env;
  return reinterpret_cast<Value>(obj);
}

Value allocFloat(Process* p, double v) {
  FloatObj* obj = reinterpret_cast<FloatObj*>(allocRaw(p, sizeof(FloatObj)));
  obj->hdr.type = kObjFloat;
  obj->hdr.arity = 0;
  obj->value = v;
  return reinterpret_cast<Value>(obj);
}

bool isClosure(Value v) {
  return isPtr(v) && reinterpret_cast<ObjHeader*>(v)->type == kObjClosure;
}

Value allocBlankCopy(Process* to, ObjHeader* old) {
  switch (old->type & ~kMarkBit) {
    case kObjTuple:
      return allocTuple(to, old->arity);
    case kObjCons:
      return allocCons(to, 0, 0);
    case kObjClosure: {
      ClosureObj* closure = reinterpret_cast<ClosureObj*>(old);
      return allocClosure(to, closure->thunk, old->arity, 0);
    }
    case kObjFloat:
      return allocFloat(to, 0.0);
    case kObjBinary: {
      ObjHeader* obj = allocRaw(to, binaryBytes(old->arity));
      obj->type = kObjBinary;
      obj->arity = old->arity;
      return reinterpret_cast<Value>(obj);
    }
    default:
      runtimeAbort("corrupt object tag");
  }
}

Value copyValue(Process* from, Process* to, Value root) {
  (void)from;
  if (!isPtr(root) || root == 0) return root;

  std::unordered_map<Value, Value> forwarding;
  std::vector<Value> pending;

  auto ensure = [&](Value v) -> Value {
    if (!isPtr(v) || v == 0) return v;
    auto found = forwarding.find(v);
    if (found != forwarding.end()) return found->second;
    ObjHeader* old = reinterpret_cast<ObjHeader*>(v);
    Value copy = allocBlankCopy(to, old);
    forwarding.emplace(v, copy);
    pending.push_back(v);
    return copy;
  };

  Value result = ensure(root);
  while (!pending.empty()) {
    Value oldValue = pending.back();
    pending.pop_back();
    Value newValue = forwarding.find(oldValue)->second;
    ObjHeader* old = reinterpret_cast<ObjHeader*>(oldValue);
    ObjHeader* copy = reinterpret_cast<ObjHeader*>(newValue);

    switch (old->type & ~kMarkBit) {
      case kObjTuple: {
        Value* src = reinterpret_cast<Value*>(old + 1);
        Value* dst = reinterpret_cast<Value*>(copy + 1);
        for (uint32_t i = 0; i < old->arity; ++i) dst[i] = ensure(src[i]);
        break;
      }
      case kObjCons: {
        ConsObj* source = reinterpret_cast<ConsObj*>(old);
        ConsObj* dest = reinterpret_cast<ConsObj*>(copy);
        dest->head = ensure(source->head);
        dest->tail = ensure(source->tail);
        break;
      }
      case kObjClosure: {
        ClosureObj* source = reinterpret_cast<ClosureObj*>(old);
        ClosureObj* dest = reinterpret_cast<ClosureObj*>(copy);
        dest->env = ensure(source->env);
        break;
      }
      case kObjFloat:
        reinterpret_cast<FloatObj*>(copy)->value =
            reinterpret_cast<FloatObj*>(old)->value;
        break;
      case kObjBinary:
        std::memcpy(reinterpret_cast<uint8_t*>(copy) + sizeof(ObjHeader),
                    reinterpret_cast<uint8_t*>(old) + sizeof(ObjHeader),
                    old->arity);
        break;
      default:
        runtimeAbort("corrupt object tag");
    }
  }
  return result;
}

// ---------------------------------------------------------------------------
// Precise per-process GC (non-moving mark-sweep)
// ---------------------------------------------------------------------------

size_t objectSize(ObjHeader* h) {
  switch (h->type & ~kMarkBit) {
    case kObjTuple:
      return tupleBytes(h->arity);
    case kObjCons:
      return sizeof(ConsObj);
    case kObjClosure:
      return sizeof(ClosureObj);
    case kObjFloat:
      return sizeof(FloatObj);
    case kObjBinary:
      return binaryBytes(h->arity);
    default:
      runtimeAbort("GC: corrupt object tag");
  }
}

void markValue(Value v, std::vector<Value>& work) {
  if (!isPtr(v) || v == 0) return;
  ObjHeader* h = reinterpret_cast<ObjHeader*>(v);
  uint32_t type = h->type & ~kMarkBit;
  if (type == kObjFree) return;
  if (h->type & kMarkBit) return;
  h->type |= kMarkBit;
  work.push_back(v);
}

// Stop-the-world for one process. Other processes keep running. Senders are
// blocked on the heap lock while a message is copied, so an object can never
// be freed while a sender still holds its pointer.
void collectGarbage(Process* p) {
  auto heapLock = p->heap.lock();
  Arena& arena = p->heap.arenaUnlocked();
  uint64_t before = arena.bytesSinceLastGc();

  std::vector<Value> work;
  work.reserve(1024);

  auto markRoots = [&]() {
    for (RootFrame& frame : p->roots) {
      for (uint64_t i = 0; i < frame.count; ++i) {
        markValue(*frame.slots[i], work);
      }
    }
  };
  markRoots();
  markValue(p->closureEntry, work);
  markValue(p->pendingExitReason, work);
  markValue(p->exitReason, work);

  size_t mailboxSize = 0;
  {
    std::lock_guard<std::mutex> mailboxLock(p->mailboxMu);
    mailboxSize = p->mailbox.size();
    for (Value message : p->mailbox) markValue(message, work);
  }

  while (!work.empty()) {
    Value v = work.back();
    work.pop_back();
    ObjHeader* h = reinterpret_cast<ObjHeader*>(v);
    switch (h->type & ~kMarkBit) {
      case kObjTuple: {
        Value* elems = reinterpret_cast<Value*>(h + 1);
        for (uint32_t i = 0; i < h->arity; ++i) markValue(elems[i], work);
        break;
      }
      case kObjCons: {
        ConsObj* cons = reinterpret_cast<ConsObj*>(h);
        markValue(cons->head, work);
        markValue(cons->tail, work);
        break;
      }
      case kObjClosure: {
        ClosureObj* closure = reinterpret_cast<ClosureObj*>(h);
        markValue(closure->env, work);
        break;
      }
      case kObjFloat:
      case kObjBinary:
        break;
      default:
        runtimeAbort("GC: corrupt object tag");
    }
  }

  size_t live = 0;
  for (HeapChunk& chunk : arena.chunksUnlocked()) {
    size_t offset = 0;
    while (offset < chunk.used) {
      ObjHeader* h = reinterpret_cast<ObjHeader*>(chunk.data.get() + offset);
      uint32_t rawType = h->type;
      if ((rawType & ~kMarkBit) == kObjFree) {
        size_t size = h->arity;
        if (size == 0) runtimeAbort("GC: zero-sized free block");
        offset += size;
        continue;
      }
      size_t size = objectSize(h);
      if (rawType & kMarkBit) {
        h->type = rawType & ~kMarkBit;
        live += size;
      } else {
        h->type = kObjFree;
        h->arity = static_cast<uint32_t>(size);
        void** next =
            reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(h) +
                                     sizeof(ObjHeader));
        *next = arena.freeListsUnlocked()[size];
        arena.freeListsUnlocked()[size] = h;
      }
      offset += size;
    }
  }

  arena.resetBytesSinceGc();
  p->gcThreshold = std::max<uint64_t>(1 << 20, live * 2);
  ++p->gcCount;
  size_t heapCapacity = arena.capacityBytesUnlocked();

  if (std::getenv("EIR_GC_TRACE")) {
    std::lock_guard<std::mutex> logLock(g_logMu);
    std::fprintf(stderr,
                 "[gc] pid=<0.%llu.0> #%llu before=%llu live=%llu next=%llu "
                 "heap=%llu roots=%zu mailbox=%zu\n",
                 static_cast<unsigned long long>(p->id),
                 static_cast<unsigned long long>(p->gcCount),
                 static_cast<unsigned long long>(before),
                 static_cast<unsigned long long>(live),
                 static_cast<unsigned long long>(p->gcThreshold),
                 static_cast<unsigned long long>(heapCapacity),
                 p->roots.size(), mailboxSize);
  }
}

// ---------------------------------------------------------------------------
// Links and exit signals
// ---------------------------------------------------------------------------

void deliverExit(Process* from, std::shared_ptr<Process> to, Value reason) {
  if (to->state.load() == kDone) return;
  bool normal = reason == atomNormal();
  bool trap = to->trapExit.load(std::memory_order_acquire);
  if (normal && !trap) return;

  // Hold the target heap lock across copying + publishing. A concurrent GC
  // uses the same lock, so the reason/tuple cannot be collected before it is
  // reachable from the mailbox or pending-exit field.
  auto heapLock = to->heap.lock();
  if (to->state.load() == kDone) return;

  Value copiedReason = copyValue(from, to.get(), reason);
  if (trap) {
    Value tuple = allocTuple(to.get(), 3);
    Value* fields = reinterpret_cast<Value*>(
        reinterpret_cast<ObjHeader*>(tuple) + 1);
    fields[0] = atomExit();
    fields[1] = makePid(from->id);
    fields[2] = copiedReason;

    std::lock_guard<std::mutex> lock(to->mailboxMu);
    if (to->state.load() == kDone) return;
    to->mailbox.push_back(tuple);
    if (to->state.load() == kBlocked) {
      to->state.store(kRunnable);
      enqueueReady(to);
    }
  } else {
    to->pendingExitReason = copiedReason;
    to->pendingExit.store(true, std::memory_order_release);

    std::lock_guard<std::mutex> lock(to->mailboxMu);
    if (to->state.load() == kBlocked) {
      to->state.store(kRunnable);
      enqueueReady(to);
    }
  }
}

Value makeExitTuple(Process* p, uint64_t fromPid, Value reason) {
  Value tuple = allocTuple(p, 3);
  Value* fields = reinterpret_cast<Value*>(
      reinterpret_cast<ObjHeader*>(tuple) + 1);
  fields[0] = atomExit();
  fields[1] = makePid(fromPid);
  fields[2] = reason;
  return tuple;
}

// ---------------------------------------------------------------------------
// Printing
// ---------------------------------------------------------------------------

const char* atomName(Value atom) {
  uint64_t id = atom >> 3;
  if (id < g_atoms.size()) return g_atoms[id].c_str();
  return "<unknown-atom>";
}

void printValue(FILE* out, Value v, int depth);

void printList(FILE* out, Value v, int depth) {
  std::fprintf(out, "[");
  bool first = true;
  while (isPtr(v) &&
         reinterpret_cast<ObjHeader*>(v)->type == kObjCons) {
    if (!first) std::fprintf(out, ",");
    first = false;
    ConsObj* cons = reinterpret_cast<ConsObj*>(v);
    printValue(out, cons->head, depth + 1);
    v = cons->tail;
  }
  if (v != kNil) {
    std::fprintf(out, "|");
    printValue(out, v, depth + 1);
  }
  std::fprintf(out, "]");
}

void printValue(FILE* out, Value v, int depth) {
  if (depth > 100) {
    std::fprintf(out, "...");
    return;
  }
  if (isInt(v)) {
    std::fprintf(out, "%lld", static_cast<long long>(intValue(v)));
    return;
  }
  if (isAtom(v)) {
    std::fprintf(out, "%s", atomName(v));
    return;
  }
  if (isPid(v)) {
    std::fprintf(out, "<0.%llu.0>",
                 static_cast<unsigned long long>(pidValue(v)));
    return;
  }
  if (isSpecial(v)) {
    if (v == kNil) {
      std::fprintf(out, "[]");
    } else {
      std::fprintf(out, "<special:%llu>", static_cast<unsigned long long>(v >> 3));
    }
    return;
  }
  if (!isPtr(v)) {
    std::fprintf(out, "<bad-value:%llx>", static_cast<unsigned long long>(v));
    return;
  }

  ObjHeader* hdr = reinterpret_cast<ObjHeader*>(v);
  switch (hdr->type) {
    case kObjTuple: {
      std::fprintf(out, "{");
      Value* elems = reinterpret_cast<Value*>(hdr + 1);
      for (uint32_t i = 0; i < hdr->arity; ++i) {
        if (i) std::fprintf(out, ",");
        printValue(out, elems[i], depth + 1);
      }
      std::fprintf(out, "}");
      break;
    }
    case kObjCons:
      printList(out, v, depth);
      break;
    case kObjFloat:
      std::fprintf(out, "%.15g", reinterpret_cast<FloatObj*>(hdr)->value);
      break;
    case kObjBinary: {
      std::fprintf(out, "<<");
      const uint8_t* bytes =
          reinterpret_cast<const uint8_t*>(hdr) + sizeof(ObjHeader);
      for (uint32_t i = 0; i < hdr->arity; ++i) {
        if (i) std::fprintf(out, ",");
        std::fprintf(out, "%u", bytes[i]);
      }
      std::fprintf(out, ">>");
      break;
    }
    case kObjClosure:
      std::fprintf(out, "<fun>");
      break;
    default:
      std::fprintf(out, "<object:%u>", hdr->type);
      break;
  }
}

std::string valueToString(Value v) {
  char* buffer = nullptr;
  size_t size = 0;
  FILE* stream = open_memstream(&buffer, &size);
  if (!stream) return "<value>";
  printValue(stream, v, 0);
  std::fclose(stream);
  std::string result(buffer ? buffer : "", size);
  std::free(buffer);
  return result;
}

// ---------------------------------------------------------------------------
// Encoding helpers
// ---------------------------------------------------------------------------

bool isFloatObject(Value v) {
  return isPtr(v) && reinterpret_cast<ObjHeader*>(v)->type == kObjFloat;
}

bool isTupleObject(Value v) {
  return isPtr(v) && reinterpret_cast<ObjHeader*>(v)->type == kObjTuple;
}

bool isConsObject(Value v) {
  return isPtr(v) && reinterpret_cast<ObjHeader*>(v)->type == kObjCons;
}

bool isProperList(Value v) {
  while (isConsObject(v)) v = reinterpret_cast<ConsObj*>(v)->tail;
  return v == kNil;
}

[[noreturn]] void arithmeticError() {
  eirRaise("bad arithmetic");
}

double asDouble(Value v) {
  if (isInt(v)) return static_cast<double>(intValue(v));
  if (isFloatObject(v)) return reinterpret_cast<FloatObj*>(v)->value;
  arithmeticError();
}

bool bothNumbers(Value a, Value b) {
  return (isInt(a) || isFloatObject(a)) && (isInt(b) || isFloatObject(b));
}

Value makeIntChecked(int64_t v) {
  if (v < kMinSmallInt || v > kMaxSmallInt) {
    eirRaise("integer overflow (bignums are not implemented yet)");
  }
  return makeInt(v);
}

bool valueEqual(Value a, Value b, bool exact = false) {
  std::vector<std::pair<Value, Value>> work;
  work.emplace_back(a, b);

  while (!work.empty()) {
    auto pair = work.back();
    work.pop_back();
    Value x = pair.first;
    Value y = pair.second;
    if (x == y) continue;

    bool xNumber = isInt(x) || isFloatObject(x);
    bool yNumber = isInt(y) || isFloatObject(y);
    if (xNumber && yNumber) {
      bool xFloat = isFloatObject(x);
      bool yFloat = isFloatObject(y);
      if (!xFloat && !yFloat) return false;  // distinct small ints
      if (xFloat && yFloat) {
        if (reinterpret_cast<FloatObj*>(x)->value !=
            reinterpret_cast<FloatObj*>(y)->value) {
          return false;
        }
        continue;
      }
      if (exact) return false;  // 1 =/= 1.0
      if (asDouble(x) != asDouble(y)) return false;
      continue;
    }

    if (!isPtr(x) || !isPtr(y)) return false;

    ObjHeader* hx = reinterpret_cast<ObjHeader*>(x);
    ObjHeader* hy = reinterpret_cast<ObjHeader*>(y);
    uint32_t tx = hx->type & ~kMarkBit;
    uint32_t ty = hy->type & ~kMarkBit;
    if (tx != ty) return false;

    switch (tx) {
      case kObjTuple: {
        if (hx->arity != hy->arity) return false;
        Value* ex = reinterpret_cast<Value*>(hx + 1);
        Value* ey = reinterpret_cast<Value*>(hy + 1);
        for (uint32_t i = 0; i < hx->arity; ++i) {
          work.emplace_back(ex[i], ey[i]);
        }
        break;
      }
      case kObjCons: {
        ConsObj* cx = reinterpret_cast<ConsObj*>(hx);
        ConsObj* cy = reinterpret_cast<ConsObj*>(hy);
        work.emplace_back(cx->head, cy->head);
        work.emplace_back(cx->tail, cy->tail);
        break;
      }
      case kObjFloat:
        if (reinterpret_cast<FloatObj*>(hx)->value !=
            reinterpret_cast<FloatObj*>(hy)->value) {
          return false;
        }
        break;
      case kObjBinary:
        if (hx->arity != hy->arity) return false;
        if (std::memcmp(reinterpret_cast<uint8_t*>(hx) + sizeof(ObjHeader),
                        reinterpret_cast<uint8_t*>(hy) + sizeof(ObjHeader),
                        hx->arity) != 0) {
          return false;
        }
        break;
      case kObjClosure:
        return false;  // identity, and x != y
      default:
        return false;
    }
  }
  return true;
}

int compareValues(Value a, Value b) {
  if ((isInt(a) || isFloatObject(a)) && (isInt(b) || isFloatObject(b))) {
    double x = asDouble(a);
    double y = asDouble(b);
    if (x < y) return -1;
    if (x > y) return 1;
    return 0;
  }
  if (isAtom(a) && isAtom(b)) {
    if (a < b) return -1;
    if (a > b) return 1;
    return 0;
  }
  if (isPid(a) && isPid(b)) {
    if (a < b) return -1;
    if (a > b) return 1;
    return 0;
  }
  eirRaise("bad comparison");
}

}  // namespace

// ---------------------------------------------------------------------------
// Public runtime ABI (extern "C", called from generated LLVM code)
// ---------------------------------------------------------------------------

extern "C" void eirRaise(const char* message) {
  Process* p = tls_proc;
  if (!p) {
    std::fprintf(stderr, "eir: fatal: %s\n", message);
    std::abort();
  }
  if (p->crash.empty()) p->crash = message;
  if (!p->terminationSet) {
    p->failed = true;
    p->exitReason = makeAtom(kAtomError);
    p->terminationSet = true;
  }
  longjmp(p->jump, 1);
}

namespace {
[[noreturn]] void eirRaiseImpl(const std::string& message) {
  eirRaise(message.c_str());
}
}  // namespace

void checkPendingExit() {
  Process* p = tls_proc;
  if (!p) return;
  if (!p->pendingExit.load(std::memory_order_acquire)) return;
  Value reason = p->pendingExitReason;
  p->pendingExit.store(false, std::memory_order_relaxed);
  p->exitReason = reason;
  p->failed = reason != atomNormal();
  p->terminationSet = true;
  if (p->crash.empty()) {
    p->crash = "linked exit: " + valueToString(reason);
  }
  longjmp(p->jump, 1);
}

[[noreturn]] void terminateProcess(Value reason, bool normal) {
  Process* p = tls_proc;
  if (!p) runtimeAbort("exit outside a process");
  p->exitReason = reason;
  p->failed = !normal;
  p->terminationSet = true;
  if (normal) {
    p->crash = "exit: normal";
  } else {
    p->crash = "exit: " + valueToString(reason);
  }
  longjmp(p->jump, 1);
}

extern "C" int eir_boot(int argc, char** argv, const char** atomNames,
                        uint64_t atomCount, Value (*entry)()) {
  (void)argc;
  (void)argv;

  g_atoms.clear();
  for (uint64_t i = 0; i < atomCount; ++i) {
    g_atoms.emplace_back(atomNames[i] ? atomNames[i] : "");
  }
  const char* builtins[] = {"true",  "false", "ok",        "error", "undefined",
                            "EXIT",  "normal", "noproc",   "trap_exit",
                            "kill"};
  for (size_t i = g_atoms.size(); i < 10; ++i) {
    g_atoms.emplace_back(builtins[i]);
  }

  g_programArgs.clear();
  for (int i = 1; i < argc; ++i) {
    g_programArgs.emplace_back(argv[i] ? argv[i] : "");
  }

  auto mainProcess = std::make_shared<Process>();
  mainProcess->id = g_nextPid.fetch_add(1);
  mainProcess->isMain = true;
  mainProcess->rawEntry = entry;
  mainProcess->setupStack();

  {
    std::lock_guard<std::mutex> lock(g_registryMu);
    g_registry[mainProcess->id] = mainProcess;
  }
  enqueueGlobal(mainProcess);

  unsigned workers = std::thread::hardware_concurrency();
  if (const char* env = std::getenv("EIR_SCHEDULERS")) {
    int requested = std::atoi(env);
    if (requested > 0) workers = static_cast<unsigned>(requested);
  }
  if (workers == 0) workers = 1;
  workers = std::min(workers, 64u);

  std::vector<std::unique_ptr<Scheduler>> schedulers;
  schedulers.reserve(workers);
  for (unsigned i = 0; i < workers; ++i) {
    auto s = std::make_unique<Scheduler>();
    s->id = static_cast<int>(i);
    schedulers.push_back(std::move(s));
  }

  std::vector<std::thread> threads;
  threads.reserve(workers);
  for (auto& s : schedulers) {
    threads.emplace_back([scheduler = s.get()]() {
      tls_sched = scheduler;
      for (;;) {
        if (g_stopping.load()) break;

        std::shared_ptr<Process> process;
        if (!scheduler->deferred.empty()) {
          process = std::move(scheduler->deferred.front());
          scheduler->deferred.pop_front();
        } else {
          std::unique_lock<std::mutex> lock(g_queueMu);
          g_queueCv.wait(lock, [] {
            return g_stopping.load() || !g_ready.empty();
          });
          if (g_stopping.load()) break;
          process = std::move(g_ready.front());
          g_ready.pop_front();
        }

        std::lock_guard<std::mutex> runLock(process->runMu);
        if (process->state.load() == kDone) continue;
        process->state.store(kRunning);
        tls_proc = process.get();
        swapcontext(&scheduler->ctx, &process->ctx);
        tls_proc = nullptr;
      }
      scheduler->deferred.clear();
      tls_sched = nullptr;
    });
  }

  {
    std::unique_lock<std::mutex> lock(g_mainMu);
    g_mainCv.wait(lock, [] { return g_mainDone; });
  }

  g_stopping.store(true);
  g_queueCv.notify_all();
  for (auto& thread : threads) {
    if (thread.joinable()) thread.join();
  }

  return g_exitCode;
}

extern "C" int eir_register_export(const char* module, const char* function,
                                    int32_t arity, void** slot) {
  if (!module || !function || !slot) return 2;
  std::lock_guard<std::mutex> lock(g_exportMu);
  auto key = std::make_tuple(std::string(module), std::string(function), arity);
  auto it = g_exports.find(key);
  if (it != g_exports.end()) {
    if (it->second.slot == slot) return 0;
    return 2;
  }
  g_exports.emplace(key, ExportRecord{module, function, arity, slot});
  return 0;
}

extern "C" int eir_hot_swap(const char* module, const char* function,
                            int32_t arity, void* implementation) {
  if (!module || !function || !implementation) return 2;
  std::lock_guard<std::mutex> lock(g_exportMu);
  auto key = std::make_tuple(std::string(module), std::string(function), arity);
  auto it = g_exports.find(key);
  if (it == g_exports.end()) return 1;
  __atomic_store_n(it->second.slot, implementation, __ATOMIC_RELEASE);
  return 0;
}

extern "C" uint64_t eir_export_count() {
  std::lock_guard<std::mutex> lock(g_exportMu);
  return g_exports.size();
}

extern "C" void eir_tick() {
  Process* p = tls_proc;
  if (!p || !tls_sched) return;
  checkPendingExit();
  if (--p->fuel > 0) return;
  p->fuel = 10000;
  p->state.store(kRunnable);
  enqueueReady(p->shared_from_this());
  swapcontext(&p->ctx, &tls_sched->ctx);
  checkPendingExit();
}

extern "C" uint64_t eir_roots_enter(uint64_t** slots, uint64_t count) {
  Process* p = tls_proc;
  if (!p) return 0;
  uint64_t token = p->roots.size();
  p->roots.push_back(RootFrame{slots, count});
  return token;
}

extern "C" void eir_roots_leave(uint64_t token) {
  Process* p = tls_proc;
  if (!p) return;
  if (token <= p->roots.size()) p->roots.resize(token);
}

extern "C" void eir_gc_point() {
  Process* p = tls_proc;
  if (!p) return;
  checkPendingExit();
  if (p->heap.bytesSinceLastGc() < p->gcThreshold) return;
  collectGarbage(p);
}

extern "C" void eir_gc_force() {
  Process* p = tls_proc;
  if (!p) return;
  checkPendingExit();
  collectGarbage(p);
}

extern "C" Value eir_self() {
  Process* p = tls_proc;
  if (!p) return 0;
  return makePid(p->id);
}

extern "C" Value eir_args() {
  Process* p = tls_proc;
  if (!p) eirRaise("args outside a process");
  Value outer = kNil;
  for (auto it = g_programArgs.rbegin(); it != g_programArgs.rend(); ++it) {
    Value chars = kNil;
    for (auto c = it->rbegin(); c != it->rend(); ++c) {
      chars = allocCons(p, makeInt(static_cast<unsigned char>(*c)), chars);
    }
    outer = allocCons(p, chars, outer);
  }
  return outer;
}

extern "C" Value eir_send(Value pidValueArg, Value message) {
  Process* self = tls_proc;
  if (!isPid(pidValueArg)) {
    eirRaise("send: expected a pid");
  }
  uint64_t targetId = pidValue(pidValueArg);

  if (self && self->id == targetId) {
    std::lock_guard<std::mutex> lock(self->mailboxMu);
    self->mailbox.push_back(message);
    return message;
  }

  std::shared_ptr<Process> target;
  {
    std::lock_guard<std::mutex> lock(g_registryMu);
    auto it = g_registry.find(targetId);
    if (it != g_registry.end()) target = it->second;
  }
  if (!target) return message;
  if (target->state.load() == kDone) return message;

  // Hold the heap lock across copy + enqueue. GC uses the same lock and scans
  // the mailbox, so a copied message cannot be collected before it is visible.
  auto heapLock = target->heap.lock();
  if (target->state.load() == kDone) return message;
  Value copied = self ? copyValue(self, target.get(), message) : message;
  {
    std::lock_guard<std::mutex> lock(target->mailboxMu);
    if (target->state.load() == kDone) return message;
    target->mailbox.push_back(copied);
    if (target->state.load() == kBlocked) {
      target->state.store(kRunnable);
      enqueueReady(target);
    }
  }
  return message;
}

extern "C" Value eir_spawn(Value closure) {
  Process* self = tls_proc;
  if (!self) eirRaise("spawn outside a process");
  if (!isClosure(closure)) eirRaise("spawn: expected a fun");

  ClosureObj* obj = reinterpret_cast<ClosureObj*>(closure);
  if (obj->hdr.arity != 0) eirRaise("spawn: fun must have arity 0");

  auto process = std::make_shared<Process>();
  process->id = g_nextPid.fetch_add(1);
  process->setupStack();
  process->closureEntry = copyValue(self, process.get(), closure);

  {
    std::lock_guard<std::mutex> lock(g_registryMu);
    g_registry[process->id] = process;
  }
  process->state.store(kRunnable);
  enqueueGlobal(process);
  return makePid(process->id);
}

extern "C" Value eirApplyClosure(Value fn, Value* args, uint32_t arity) {
  if (!isClosure(fn)) eirRaise("apply: expected a fun");
  ClosureObj* closure = reinterpret_cast<ClosureObj*>(fn);
  if (closure->hdr.arity != arity) eirRaise("apply: wrong number of arguments");
  using Thunk = Value (*)(Value, Value*);
  auto thunk = reinterpret_cast<Thunk>(closure->thunk);
  return thunk(closure->env, args);
}

extern "C" Value eir_apply(Value fn, Value* args, uint32_t arity) {
  return eirApplyClosure(fn, args, arity);
}

extern "C" Value eir_spawn_link(Value closure) {
  Process* self = tls_proc;
  if (!self) eirRaise("spawn_link outside a process");
  if (!isClosure(closure)) eirRaise("spawn_link: expected a fun");

  ClosureObj* obj = reinterpret_cast<ClosureObj*>(closure);
  if (obj->hdr.arity != 0) eirRaise("spawn_link: fun must have arity 0");

  auto process = std::make_shared<Process>();
  process->id = g_nextPid.fetch_add(1);
  process->setupStack();
  process->closureEntry = copyValue(self, process.get(), closure);

  {
    std::lock_guard<std::mutex> lock(g_registryMu);
    g_registry[process->id] = process;
  }
  {
    std::lock_guard<std::mutex> lock(g_linksMu);
    self->links.insert(process->id);
    process->links.insert(self->id);
  }
  process->state.store(kRunnable);
  enqueueGlobal(process);
  return makePid(process->id);
}

extern "C" Value eir_link(Value pidValueArg) {
  Process* self = tls_proc;
  if (!self) eirRaise("link outside a process");
  if (!isPid(pidValueArg)) eirRaise("link: expected a pid");
  uint64_t targetId = pidValue(pidValueArg);
  if (targetId == self->id) eirRaise("link: cannot link to self");

  std::shared_ptr<Process> target;
  {
    std::lock_guard<std::mutex> lock(g_registryMu);
    auto it = g_registry.find(targetId);
    if (it != g_registry.end()) target = it->second;
  }
  auto deadLink = [&]() -> bool {
    if (self->trapExit.load(std::memory_order_acquire)) {
      Value tuple = makeExitTuple(self, targetId, atomNoproc());
      std::lock_guard<std::mutex> lock(self->mailboxMu);
      self->mailbox.push_back(tuple);
      return true;
    }
    return false;
  };
  if (!target) {
    if (deadLink()) return atomTrue();
    terminateProcess(atomNoproc(), false);
  }

  bool dead = false;
  {
    std::lock_guard<std::mutex> lock(g_linksMu);
    if (target->state.load() == kDone) {
      dead = true;
    } else {
      self->links.insert(targetId);
      target->links.insert(self->id);
    }
  }
  if (dead) {
    if (deadLink()) return atomTrue();
    terminateProcess(atomNoproc(), false);
  }
  return atomTrue();
}

extern "C" Value eir_unlink(Value pidValueArg) {
  Process* self = tls_proc;
  if (!self) eirRaise("unlink outside a process");
  if (!isPid(pidValueArg)) eirRaise("unlink: expected a pid");
  uint64_t targetId = pidValue(pidValueArg);
  if (targetId == self->id) return atomTrue();

  std::shared_ptr<Process> target;
  {
    std::lock_guard<std::mutex> lock(g_registryMu);
    auto it = g_registry.find(targetId);
    if (it != g_registry.end()) target = it->second;
  }
  if (!target) return atomTrue();
  {
    std::lock_guard<std::mutex> lock(g_linksMu);
    self->links.erase(targetId);
    target->links.erase(self->id);
  }
  return atomTrue();
}

extern "C" Value eir_process_flag(Value flag, Value value) {
  Process* p = tls_proc;
  if (!p) eirRaise("process_flag outside a process");
  if (flag != atomTrapExit()) eirRaise("process_flag: unsupported flag");
  bool newValue;
  if (value == atomTrue()) {
    newValue = true;
  } else if (value == atomFalse()) {
    newValue = false;
  } else {
    eirRaise("process_flag: expected a boolean");
  }
  bool oldValue = p->trapExit.exchange(newValue);
  return boolean(oldValue);
}

// A receive predicate: returns 0 for no match, or the 1-based clause number.
using RecvPredicate = int32_t (*)(Value, Value*, Value*);

extern "C" Value eir_receive(RecvPredicate predicate, Value* binds,
                             uint32_t nBinds, Value* outer, uint32_t nOuter,
                             int32_t* clauseOut) {
  (void)nBinds;
  (void)nOuter;
  Process* p = tls_proc;
  if (!p) eirRaise("receive outside a process");

  eir_gc_point();

  for (;;) {
    checkPendingExit();
    eir_gc_point();

    std::vector<Value> snapshot;
    {
      std::lock_guard<std::mutex> lock(p->mailboxMu);
      snapshot.assign(p->mailbox.begin(), p->mailbox.end());
    }

    // Predicates may call user code, which may GC. Root the snapshot slots so
    // their values are updated if the heap moves under us.
    std::vector<Value*> snapshotSlots;
    snapshotSlots.reserve(snapshot.size());
    for (Value& value : snapshot) snapshotSlots.push_back(&value);
    uint64_t snapshotToken = p->roots.size();
    p->roots.push_back(RootFrame{snapshotSlots.data(), snapshot.size()});

    for (size_t i = 0; i < snapshot.size(); ++i) {
      int32_t clause = predicate(snapshot[i], binds, outer);
      if (clause > 0) {
        checkPendingExit();
        Value matched = 0;
        {
          std::lock_guard<std::mutex> lock(p->mailboxMu);
          // The mailbox is append-only except for this process. Indices remain
          // stable even if a GC inside the predicate moved the values.
          if (i < p->mailbox.size()) {
            matched = p->mailbox[i];
            p->mailbox.erase(p->mailbox.begin() + static_cast<long>(i));
          } else {
            matched = snapshot[i];
          }
        }
        p->roots.resize(snapshotToken);
        *clauseOut = clause;
        return matched;
      }
    }

    p->roots.resize(snapshotToken);

    // A predicate may have caused a linked exit without blocking; honor it
    // before sleeping in the mailbox wait.
    checkPendingExit();

    bool pendingBeforeBlock = false;
    {
      std::lock_guard<std::mutex> lock(p->mailboxMu);
      if (p->mailbox.size() > snapshot.size()) continue;
      pendingBeforeBlock =
          p->pendingExit.load(std::memory_order_acquire);
      if (!pendingBeforeBlock) p->state.store(kBlocked);
    }
    if (pendingBeforeBlock) checkPendingExit();
    swapcontext(&p->ctx, &tls_sched->ctx);
    // Woken by the sender; scan again.
  }
}

extern "C" Value eir_tuple_alloc(int32_t arity) {
  Process* p = tls_proc;
  if (!p) eirRaise("allocation outside a process");
  if (arity < 0) eirRaise("tuple: negative arity");
  return allocTuple(p, static_cast<uint32_t>(arity));
}

extern "C" Value eir_cons(Value head, Value tail) {
  Process* p = tls_proc;
  if (!p) eirRaise("allocation outside a process");
  return allocCons(p, head, tail);
}

extern "C" Value eir_float_new(double value) {
  Process* p = tls_proc;
  if (!p) eirRaise("allocation outside a process");
  return allocFloat(p, value);
}

extern "C" Value eir_closure_new(void* thunk, int32_t arity, Value env) {
  Process* p = tls_proc;
  if (!p) eirRaise("allocation outside a process");
  if (arity < 0) eirRaise("closure: negative arity");
  return allocClosure(p, thunk, static_cast<uint32_t>(arity), env);
}

extern "C" Value eir_string_new(const char* bytes, uint64_t length) {
  Process* p = tls_proc;
  if (!p) eirRaise("allocation outside a process");
  Value list = kNil;
  for (uint64_t i = length; i > 0; --i) {
    list = allocCons(p, makeInt(static_cast<unsigned char>(bytes[i - 1])), list);
  }
  return list;
}

extern "C" Value eir_add(Value a, Value b) {
  if (isInt(a) && isInt(b)) {
    int64_t result;
    if (__builtin_add_overflow(intValue(a), intValue(b), &result)) {
      eirRaise("integer overflow (bignums are not implemented yet)");
    }
    return makeIntChecked(result);
  }
  if (bothNumbers(a, b)) {
    Process* p = tls_proc;
    return allocFloat(p, asDouble(a) + asDouble(b));
  }
  arithmeticError();
}

extern "C" Value eir_sub(Value a, Value b) {
  if (isInt(a) && isInt(b)) {
    int64_t result;
    if (__builtin_sub_overflow(intValue(a), intValue(b), &result)) {
      eirRaise("integer overflow (bignums are not implemented yet)");
    }
    return makeIntChecked(result);
  }
  if (bothNumbers(a, b)) {
    return allocFloat(tls_proc, asDouble(a) - asDouble(b));
  }
  arithmeticError();
}

extern "C" Value eir_mul(Value a, Value b) {
  if (isInt(a) && isInt(b)) {
    int64_t result;
    if (__builtin_mul_overflow(intValue(a), intValue(b), &result)) {
      eirRaise("integer overflow (bignums are not implemented yet)");
    }
    return makeIntChecked(result);
  }
  if (bothNumbers(a, b)) {
    return allocFloat(tls_proc, asDouble(a) * asDouble(b));
  }
  arithmeticError();
}

extern "C" Value eir_div(Value a, Value b) {
  if (!bothNumbers(a, b)) arithmeticError();
  double divisor = asDouble(b);
  if (divisor == 0.0) eirRaise("division by zero");
  return allocFloat(tls_proc, asDouble(a) / divisor);
}

extern "C" Value eir_idiv(Value a, Value b) {
  if (!isInt(a) || !isInt(b)) arithmeticError();
  int64_t divisor = intValue(b);
  if (divisor == 0) eirRaise("division by zero");
  return makeIntChecked(intValue(a) / divisor);
}

extern "C" Value eir_rem(Value a, Value b) {
  if (!isInt(a) || !isInt(b)) arithmeticError();
  int64_t divisor = intValue(b);
  if (divisor == 0) eirRaise("division by zero");
  return makeIntChecked(intValue(a) % divisor);
}

extern "C" Value eir_neg(Value a) {
  if (isInt(a)) {
    return makeIntChecked(-intValue(a));
  }
  if (isFloatObject(a)) {
    return allocFloat(tls_proc, -reinterpret_cast<FloatObj*>(a)->value);
  }
  arithmeticError();
}

extern "C" Value eir_equal(Value a, Value b) {
  return boolean(valueEqual(a, b));
}

extern "C" Value eir_exact_equal(Value a, Value b) {
  return boolean(valueEqual(a, b, true));
}

extern "C" Value eir_not_equal(Value a, Value b) {
  return boolean(!valueEqual(a, b));
}

extern "C" Value eir_lt(Value a, Value b) {
  return boolean(compareValues(a, b) < 0);
}

extern "C" Value eir_le(Value a, Value b) {
  return boolean(compareValues(a, b) <= 0);
}

extern "C" Value eir_gt(Value a, Value b) {
  return boolean(compareValues(a, b) > 0);
}

extern "C" Value eir_ge(Value a, Value b) {
  return boolean(compareValues(a, b) >= 0);
}

extern "C" Value eir_not(Value a) {
  if (a == atomTrue()) return atomFalse();
  if (a == atomFalse()) return atomTrue();
  eirRaise("not: expected a boolean");
}

extern "C" int eir_match_float(Value value, double expected) {
  if (!isFloatObject(value)) return 0;
  return reinterpret_cast<FloatObj*>(value)->value == expected;
}

extern "C" Value eir_print(Value value) {
  std::lock_guard<std::mutex> lock(g_logMu);
  printValue(stdout, value, 0);
  std::fflush(stdout);
  return atomOk();
}

extern "C" Value eir_println(Value value) {
  std::lock_guard<std::mutex> lock(g_logMu);
  printValue(stdout, value, 0);
  std::fprintf(stdout, "\n");
  std::fflush(stdout);
  return atomOk();
}

extern "C" Value eir_length(Value value) {
  uint64_t length = 0;
  Value current = value;
  while (isConsObject(current)) {
    ++length;
    current = reinterpret_cast<ConsObj*>(current)->tail;
  }
  if (current != kNil) eirRaise("length: not a proper list");
  return makeInt(static_cast<int64_t>(length));
}

extern "C" Value eir_tuple_size(Value value) {
  if (!isTupleObject(value)) eirRaise("tuple_size: not a tuple");
  return makeInt(reinterpret_cast<ObjHeader*>(value)->arity);
}

extern "C" Value eir_is_integer(Value value) {
  return boolean(isInt(value));
}

extern "C" Value eir_is_atom(Value value) {
  return boolean(isAtom(value));
}

extern "C" Value eir_is_pid(Value value) {
  return boolean(isPid(value));
}

extern "C" Value eir_is_float(Value value) {
  return boolean(isFloatObject(value));
}

extern "C" Value eir_is_tuple(Value value) {
  return boolean(isTupleObject(value));
}

extern "C" Value eir_is_list(Value value) {
  return boolean(isProperList(value));
}

extern "C" Value eir_function_clause(const char* module, const char* function,
                                     uint32_t arity) {
  std::string message = "no function clause matching " + std::string(module) +
                        ":" + function + "/" + std::to_string(arity);
  eirRaiseImpl(message);
}

extern "C" Value eir_case_clause() {
  eirRaiseImpl("no case clause matching");
}

extern "C" Value eir_badmatch(const char* what) {
  eirRaiseImpl(std::string("bad match: ") + what);
}

extern "C" Value eir_badarg(const char* what) {
  eirRaiseImpl(std::string("bad argument: ") + what);
}

extern "C" Value eir_exit(Value reason) {
  terminateProcess(reason, reason == atomNormal());
}
