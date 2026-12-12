// NCAA Football 14: game-specific host code.
//
// Every address belongs to default.xex 0.0.0.2 (title 454109B6, media 25ACE521),
// as pinned in disc-manifest.json.

#include "ncaa14_pch.h"

#include <sched.h>
#include <time.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>

#include <rex/kernel/object/kernel_thread.h>
#include <rex/logging/log_category.h>

namespace {

uint32_t LoadWord(const uint8_t* base, uint32_t address) {
  uint32_t value;
  std::memcpy(&value, base + address, sizeof(value));
  return __builtin_bswap32(value);
}

}  // namespace

// EA's semaphore class (sub_82B6E310 waits, sub_82B6E420 posts; +0 kernel handle, +4 count, below
// zero by the number of waiting threads, +12 limit, +16 set when only this process uses it). EA's
// condition variable, its thread pools, its streaming and its movie player are built on it.
//
// The console gives a released semaphore to the thread that has waited longest, as part of the
// release. A host semaphore only wakes that thread, so one that arrives before it has run can take
// the post instead. The movie player needs the console's rule: its thread offers the first picture
// and waits on a condition for the answer, and the render thread answers, then polls the same
// condition with a zero timeout. When that poll took the answer, the movie never began and the
// game stayed on a black screen at start (5 of 18 starts on a Mac).
//
// So the semaphores of one process are kept here: the threads wait in a queue in the order they
// arrive, a post goes to the first of them, and the count in guest memory keeps the game's meaning.
namespace {

struct Waiter {
  std::condition_variable wake;
  bool granted = false;
};

struct SemaphoreShard {
  std::mutex mutex;
  std::deque<std::pair<uint32_t, Waiter*>> waiters;  // guest address of the semaphore, in order
};

SemaphoreShard& ShardFor(uint32_t semaphore) {
  static std::array<SemaphoreShard, 256> shards;
  return shards[(semaphore >> 2 ^ semaphore >> 10) % shards.size()];
}

constexpr uint32_t kWaitForever = 0xFFFFFFFF;
constexpr int64_t kWaitTimedOut = -2;
constexpr int64_t kPostRefused = -1;

}  // namespace

REX_EXTERN(sub_82B6DEB0);  // turns a timeout (none, at once, or a time) into milliseconds
REX_EXTERN(__imp__sub_82B6E310);
REX_HOOK_RAW(sub_82B6E310) {
  using Clock = std::chrono::steady_clock;
  using rex::kernel::KernelThread;
  const uint32_t semaphore = ctx.r3.u32;
  if (REX_LOAD_U8(semaphore + 16) == 0) {
    __imp__sub_82B6E310(ctx, base);
    return;
  }
  const uint64_t return_address = ctx.lr;
  ctx.r3.s64 = static_cast<int32_t>(REX_LOAD_U32(ctx.r4.u32));
  sub_82B6DEB0(ctx, base);
  ctx.lr = return_address;
  const uint32_t wait_ms = ctx.r3.u32;

  SemaphoreShard& shard = ShardFor(semaphore);
  std::unique_lock lock(shard.mutex);
  auto count = [&] { return static_cast<int32_t>(REX_LOAD_U32(semaphore + 4)); };
  auto add = [&](int32_t change) { REX_STORE_U32(semaphore + 4, count() + change); };
  if (count() > 0) {
    add(-1);
    ctx.r3.s64 = count();
    return;
  }
  if (wait_ms == 0) {
    ctx.r3.s64 = kWaitTimedOut;
    return;
  }
  Waiter self;
  auto enter = [&] { shard.waiters.emplace_back(semaphore, &self); add(-1); };
  auto leave = [&] {
    std::erase_if(shard.waiters, [&](const auto& entry) { return entry.second == &self; });
    add(1);
  };
  enter();
  const auto deadline = Clock::now() + std::chrono::milliseconds(wait_ms);
  while (!self.granted) {
    // In slices, so that closing the title can stop a thread that waits here.
    auto until = Clock::now() + std::chrono::milliseconds(100);
    if (wait_ms != kWaitForever) {
      until = std::min(until, deadline);
    }
    if (self.wake.wait_until(lock, until, [&] { return self.granted; })) {
      break;
    }
    if (wait_ms != kWaitForever && Clock::now() >= deadline) {
      leave();
      ctx.r3.s64 = kWaitTimedOut;
      return;
    }
    if (KernelThread::IsStopPending()) {
      leave();
      lock.unlock();
      KernelThread::CheckStop();  // ends the thread
      lock.lock();
      enter();
    }
  }
  ctx.r3.s64 = std::max(count(), 0);
}

REX_EXTERN(__imp__sub_82B6E420);
REX_HOOK_RAW(sub_82B6E420) {
  const uint32_t semaphore = ctx.r3.u32;
  const int32_t posts = ctx.r4.s32;
  if (posts <= 0 || REX_LOAD_U8(semaphore + 16) == 0) {
    __imp__sub_82B6E420(ctx, base);
    return;
  }
  SemaphoreShard& shard = ShardFor(semaphore);
  std::lock_guard lock(shard.mutex);
  const int32_t count = static_cast<int32_t>(REX_LOAD_U32(semaphore + 4));
  const int32_t limit = static_cast<int32_t>(REX_LOAD_U32(semaphore + 12));
  if (int64_t(count) + posts > limit) {
    ctx.r3.s64 = kPostRefused;
    return;
  }
  REX_STORE_U32(semaphore + 4, count + posts);
  int32_t left = posts;
  for (auto entry = shard.waiters.begin(); left > 0 && entry != shard.waiters.end();) {
    if (entry->first != semaphore) {
      ++entry;
      continue;
    }
    Waiter* next = entry->second;
    entry = shard.waiters.erase(entry);
    next->granted = true;
    next->wake.notify_one();
    --left;
  }
  ctx.r3.s64 = std::max(count + posts, 0);
}

// The XDK Direct3D library waits for the GPU (ring buffer space, fences) in loops that call
// sub_82495D48 with a wait record on the stack (+0 device, +4 reason, +20 start timebase). It
// pauses with 32 db16cyc instructions, checks for a GPU hang, and returns 1 to keep waiting. The
// pause translates to nothing, so the waiting thread would spin a host core. A check that says
// "keep waiting" yields during the first millisecond of a wait, so short waits end as soon as the
// GPU catches up, and sleeps 0.1 ms at a time after that.
REX_EXTERN(__imp__sub_82495D48);
REX_HOOK_RAW(sub_82495D48) {
  using Clock = std::chrono::steady_clock;
  thread_local uint32_t wait_record = 0;
  thread_local uint32_t wait_started_tb = 0;
  thread_local Clock::time_point wait_started;
  const uint32_t record = ctx.r3.u32;
  __imp__sub_82495D48(ctx, base);
  if (ctx.r3.u32 == 0) {
    return;
  }
  const uint32_t started_tb = LoadWord(base, record + 20);
  const auto now = Clock::now();
  if (record != wait_record || started_tb != wait_started_tb) {
    wait_record = record;
    wait_started_tb = started_tb;
    wait_started = now;
  }
  if (now - wait_started < std::chrono::milliseconds(1)) {
    sched_yield();
  } else {
    const timespec pause = {0, 100000};
    nanosleep(&pause, nullptr);
  }
}

// Direct3D's swap scheduler, called from the graphics interrupt when the GPU reaches a swap. Bits
// 8-11 of its argument hold the refreshes the game asks for between pictures: 1 (60 FPS) in menus
// and while a play runs, 2 (30 FPS) in replays and close-ups. One window of the renderer's frame
// line can hold both, so its rate alone says little. This only logs, for every 300 pictures, how
// many of each kind were asked for and how many of those stayed up longer than asked.
REX_EXTERN(__imp__sub_824A9D18);
REX_HOOK_RAW(sub_824A9D18) {
  static uint32_t pictures = 0, asked60 = 0, late60 = 0, asked30 = 0, late30 = 0;
  const uint32_t interval = (ctx.r3.u32 >> 8) & 0xF;
  // The kernel variable VdGlobalDevice holds the device; +16960 is the refresh of the last picture.
  const uint32_t device = REX_LOAD_U32(REX_LOAD_U32(0x820008FC));
  const uint32_t before = device ? REX_LOAD_U32(device + 16960) : 0;
  __imp__sub_824A9D18(ctx, base);
  if (device == 0) {
    return;
  }
  const uint32_t held = REX_LOAD_U32(device + 16960) - before;
  if (interval <= 1) {
    ++asked60;
    late60 += held > 1;
  } else {
    ++asked30;
    late30 += held > interval;
  }
  if (++pictures == 300) {
    REXLOG_INFO("Pacing: asked for 60 FPS on {} pictures, {} late; for 30 FPS on {}, {} late",
                asked60, late60, asked30, late30);
    pictures = asked60 = late60 = asked30 = late30 = 0;
  }
}

// The object that looks up EA's servers (564 bytes, pointer at 0x83E51850) holds a reply buffer at
// +124 and an "open" flag at +128. The game creates it without clearing either, connect fills in
// the buffer only after XTitleServerCreateEnumerator succeeds, and disconnect always frees it. On
// a console that call succeeds with or without a connection; the runtime has no servers to list
// and returns an error, so leaving the match screen freed whatever was in memory and crashed.
// Both fields start cleared here, and the buffer is cleared again once it is freed.
REX_EXTERN(__imp__sub_826A66D0);
REX_HOOK_RAW(sub_826A66D0) {
  constexpr uint32_t kServerLookup = 0x83E51850;
  const bool exists = REX_LOAD_U32(kServerLookup) != 0;
  __imp__sub_826A66D0(ctx, base);
  const uint32_t object = REX_LOAD_U32(kServerLookup);
  if (!exists && object != 0) {
    REX_STORE_U32(object + 124, 0);
    REX_STORE_U8(object + 128, 0);
  }
}

REX_EXTERN(__imp__sub_826A6D60);
REX_HOOK_RAW(sub_826A6D60) {
  const uint32_t object = ctx.r3.u32;
  __imp__sub_826A6D60(ctx, base);
  REX_STORE_U32(object + 124, 0);
}
