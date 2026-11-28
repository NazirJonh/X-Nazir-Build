/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * \file
 * \ingroup bke
 *
 * Lightweight counters for the cropped-row (Curve Patch content rectangle) hot path, so a
 * pan/zoom regression in the Image Editor can be told apart: per-draw content validation and
 * image acquisitions, the composite description's cost and hash stability, and the cache's reason
 * for rebuilding. Printing is rate-limited to one line per second.
 *
 * Off unless the environment variable `BLENDER_PBR_PERF` is set, like #BKE_paint_perf_debug.hh.
 * While disabled every call site tests #enabled() first, so the counters are not touched and no
 * clock is read; the interesting failure (a redraw paying for every channel map) is still one the
 * flag measures on demand. Not a profiling framework: #BLENDER_PBR_PERF remains the per-scope
 * timer.
 *
 * The counters are atomic because several of the guarded functions are also reached from render and
 * bake workers. Only the no-op `enabled()` load is paid when the flag is off; when it is on,
 * increments are relaxed and the log itself is printed on the main thread only.
 */

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "BLI_threads.h"
#include "BLI_time.h"

namespace blender::bke::cpatch_perf {

/** Whether the `BLENDER_PBR_PERF` diagnostics are enabled. Read once, like the perf timers'. */
inline bool enabled()
{
  static const bool value = std::getenv("BLENDER_PBR_PERF") != nullptr;
  return value;
}

struct Stats {
  /* BKE_paint_layers_regenerate_tagged. */
  std::atomic<uint64_t> regen_calls{0};
  std::atomic<uint64_t> regen_validate{0};
  std::atomic<uint64_t> regen_rebuilt{0};
  std::atomic<double> regen_ms{0.0};

  /* BKE_paint_layers_content_rect_sync. */
  std::atomic<uint64_t> sync_calls{0};
  std::atomic<uint64_t> sync_rows{0};
  std::atomic<uint64_t> sync_valid{0};
  std::atomic<uint64_t> sync_unreadable{0};
  std::atomic<uint64_t> sync_invalid{0};
  std::atomic<uint64_t> sync_forgot{0};
  std::atomic<double> sync_ms{0.0};

  /* BKE_paint_layers_content_rect_get{,_unchecked}: the checked one acquires maps. */
  std::atomic<uint64_t> rect_get_checked{0};
  std::atomic<uint64_t> rect_get_unchecked{0};
  std::atomic<uint64_t> image_acquires{0};

  /* BKE_paint_layers_composite_image_layers. */
  std::atomic<uint64_t> composite_describe_calls{0};
  std::atomic<uint64_t> composite_full_calls{0};
  std::atomic<uint64_t> composite_layers{0};
  std::atomic<double> composite_describe_ms{0.0};
  std::atomic<double> composite_full_ms{0.0};
  std::atomic<uint64_t> stack_hash_calls{0};
  std::atomic<uint64_t> describe_hash_changes{0};
  /* Main-thread only: written while describing and read by #maybe_log. */
  uint64_t last_describe_hash[16] = {};
  bool have_describe_hash[16] = {};

  /* BKE_paint_material_composite_cache_ensure. */
  std::atomic<uint64_t> cache_calls{0};
  std::atomic<uint64_t> cache_rebuild_all{0};
  std::atomic<uint64_t> cache_hash_mismatch{0};
  std::atomic<uint64_t> cache_dirty_full{0};
  std::atomic<uint64_t> cache_region{0};
  std::atomic<uint64_t> cache_none{0};

  /* Image partial-update bookkeeping, the source of a full cache rebuild. */
  std::atomic<uint64_t> mark_full_calls{0};
  std::atomic<uint64_t> poll_full_results{0};
  /* Main-thread only, like the counts' log line. */
  char last_mark_full_image[64] = "";
  char last_poll_full_image[64] = "";
};

inline Stats &stats()
{
  static Stats stats;
  return stats;
}

/** Relaxed increment: the counts only need to be readable, not ordered against anything. */
inline void count(std::atomic<uint64_t> &counter, const uint64_t amount = 1)
{
  counter.fetch_add(amount, std::memory_order_relaxed);
}

/** Relaxed accumulation; `fetch_add` for doubles is C++20, so this stays a CAS loop. */
inline void add(std::atomic<double> &accumulator, const double amount)
{
  double current = accumulator.load(std::memory_order_relaxed);
  while (!accumulator.compare_exchange_weak(current,
                                            current + amount,
                                            std::memory_order_relaxed))
  {
  }
}

inline uint64_t load(const std::atomic<uint64_t> &counter)
{
  return counter.load(std::memory_order_relaxed);
}

inline double load(const std::atomic<double> &accumulator)
{
  return accumulator.load(std::memory_order_relaxed);
}

/** Seconds since the last printed line; starts at zero so the first call prints at once. */
inline double &last_log_time()
{
  static double last = 0.0;
  return last;
}

inline uint64_t &last_log_total()
{
  static uint64_t total = 0;
  return total;
}

inline uint64_t stats_total(const Stats &s)
{
  return load(s.regen_calls) + load(s.sync_calls) + load(s.rect_get_checked) +
         load(s.rect_get_unchecked) + load(s.composite_describe_calls) +
         load(s.composite_full_calls) + load(s.cache_calls) + load(s.mark_full_calls);
}

/**
 * Print one summary line when a second has passed and anything happened since the previous line.
 * \a where names the caller, so a line that shows up while an unrelated redraw runs can still be
 * attributed.
 *
 * Main thread only, and a no-op while the flag is off: the counters are writable from workers, but
 * the log is not a place to interleave their lines.
 */
inline void maybe_log(const char *where)
{
  if (!enabled() || !BLI_thread_is_main()) {
    return;
  }
  const Stats &s = stats();
  const uint64_t total = stats_total(s);
  if (total == last_log_total()) {
    return;
  }
  const double now = BLI_time_now_seconds();
  if (now - last_log_time() < 1.0) {
    return;
  }
  last_log_time() = now;
  last_log_total() = total;
  printf("[DEBUG-cpatch-perf] %s calls=%llu | regen calls=%llu validate=%llu rebuilt=%llu "
         "ms=%.2f | sync calls=%llu rows=%llu valid=%llu unread=%llu invalid=%llu forgot=%llu "
         "ms=%.2f | rect_get checked=%llu unchecked=%llu acquires=%llu | describe calls=%llu "
         "layers=%llu ms=%.2f | full calls=%llu ms=%.2f | hash calls=%llu | "
         "desc_changed=%llu | cache calls=%llu all=%llu hash=%llu dirty=%llu "
         "region=%llu none=%llu | "
         "mark_full=%llu (%s) poll_full=%llu (%s)\n",
         where,
         static_cast<unsigned long long>(total),
         static_cast<unsigned long long>(load(s.regen_calls)),
         static_cast<unsigned long long>(load(s.regen_validate)),
         static_cast<unsigned long long>(load(s.regen_rebuilt)),
         load(s.regen_ms),
         static_cast<unsigned long long>(load(s.sync_calls)),
         static_cast<unsigned long long>(load(s.sync_rows)),
         static_cast<unsigned long long>(load(s.sync_valid)),
         static_cast<unsigned long long>(load(s.sync_unreadable)),
         static_cast<unsigned long long>(load(s.sync_invalid)),
         static_cast<unsigned long long>(load(s.sync_forgot)),
         load(s.sync_ms),
         static_cast<unsigned long long>(load(s.rect_get_checked)),
         static_cast<unsigned long long>(load(s.rect_get_unchecked)),
         static_cast<unsigned long long>(load(s.image_acquires)),
         static_cast<unsigned long long>(load(s.composite_describe_calls)),
         static_cast<unsigned long long>(load(s.composite_layers)),
         load(s.composite_describe_ms),
         static_cast<unsigned long long>(load(s.composite_full_calls)),
         load(s.composite_full_ms),
         static_cast<unsigned long long>(load(s.stack_hash_calls)),
         static_cast<unsigned long long>(load(s.describe_hash_changes)),
         static_cast<unsigned long long>(load(s.cache_calls)),
         static_cast<unsigned long long>(load(s.cache_rebuild_all)),
         static_cast<unsigned long long>(load(s.cache_hash_mismatch)),
         static_cast<unsigned long long>(load(s.cache_dirty_full)),
         static_cast<unsigned long long>(load(s.cache_region)),
         static_cast<unsigned long long>(load(s.cache_none)),
         static_cast<unsigned long long>(load(s.mark_full_calls)),
         s.last_mark_full_image,
         static_cast<unsigned long long>(load(s.poll_full_results)),
         s.last_poll_full_image);
  fflush(stdout);
}

}  // namespace blender::bke::cpatch_perf
