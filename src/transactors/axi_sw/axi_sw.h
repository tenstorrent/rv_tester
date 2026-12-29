// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cinttypes>
#include <cstdio>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <cassert>
#include <iostream>
#include <type_traits>
#include <tuple>
#include <string_view>
#include <queue>
#include <ranges>
#include <iterator>
#include "src/transactors/axi_sw/axi.h"
#include "svdpi.h"

#include "cvm/topology.hpp"
#include "cvm/plusargs.hpp"
#include "cvm/registry.hpp"
#include "cvm/bitmanip.hpp"
#include "cvm/logger.hpp"
#include "cvm/random.hpp"
#include "rv_tester_plusargs.h"
#include "rv_tester_transactions.hpp"

DECLARE_bool(cb_async); // defined by CVM, Controls sync vs async DPI callback execution. Default sync (polls each cycle); async spawns a thread to drain callbacks independently.

#include "axi_sw_plusargs.h"

namespace _axi_sw {

inline std::tuple<bool, uint64_t, uint64_t> get_uint64_pair(std::string_view value) {
  using std::operator""sv;
  auto range = std::views::split(value, ":"sv);
  if (std::distance(range.begin(), range.end()) != 2) {
    cvm::log(cvm::ERROR, "Expecting <min>:<max> format for add response latency range: %s\n", value);
    return {false, 0, 0};
  }

  auto it = range.begin();
  auto min = std::stoull(std::string((*it).begin(), (*it).end()), nullptr, 0);
  it = std::next(it, 1);
  auto max = std::stoull(std::string((*it).begin(), (*it).end()), nullptr, 0);

  if ((min >= max) || (max >= 65536)) {
    cvm::log(cvm::ERROR, "Invalid add response latency range: %s, must be <= 65535 and min < max\n", value);
    return {false, min, max};
  }
  return {true, min, max};
}

inline std::string string_to_lower(const std::string& s) {
  std::string result = s;
  std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c) { return std::tolower(c); });
  return result;
}

inline bool axi_sw_destroyed = false;

extern "C" {
void axi_sw_b(axi::id_t id, axi::resp_t resp, uint16_t latency);
void axi_sw_r_8(axi::id_t id, axi::resp_t resp, const axi::datum_t* data, axi::last_t last, uint16_t latency);
void axi_sw_r_16(axi::id_t id, axi::resp_t resp, const axi::datum_t* data, axi::last_t last, uint16_t latency);
void axi_sw_r_32(axi::id_t id, axi::resp_t resp, const axi::datum_t* data, axi::last_t last, uint16_t latency);
void axi_sw_r_64(axi::id_t id, axi::resp_t resp, const axi::datum_t* data, axi::last_t last, uint16_t latency);
}
} // namespace _axi_sw

struct axi_sw_reset_t {};

struct axi_sw_defs {

  typedef std::uint32_t r_q_ptr_t;
  typedef std::uint32_t b_q_ptr_t;

  struct r_q_ptr_blocking_update_t {
    std::uint64_t clock;
    r_q_ptr_t r_ptr;
    bool* successful;
    std::atomic<bool>* done;
    bool* device_exempt; // set when a device access is still in flight (its data needs the DUT)
  };

  struct reorder_q_flush_t {};

  // +axi_sw_sync: the RTL hands every accepted AW / W beat / AR of one clock to the host through one blocking import
  // (axi_sw_sync_req, emulator stopped) instead of the streaming aws/ws/ars messages, and the import returns only when
  // the host is quiescent: everything it can do without more DUT input is done and its read data is in the RTL queue.
  // The RTL read queue is then a function of the DUT's own request sequence, not of host timing.
  struct sync_stats_t {
    std::atomic<std::uint64_t> calls{0};         // axi_sw_sync_req imports
    std::atomic<std::uint64_t> polls{0};         // quiescence polls
    std::atomic<std::uint64_t> timeouts{0};      // imports that returned non-quiescent after +axi_sw_sync_wait_us
    std::atomic<std::uint64_t> ret_dut{0};       // returns with a transaction in the model that needs the DUT (device)
    std::atomic<std::uint64_t> ret_fifo_full{0}; // returns with read data held back by a full RTL R queue
    std::atomic<std::uint64_t> ret_mutex{0};     // returns because the callback thread was inside a push
    std::atomic<std::int64_t> max_wait_ns{0};
    std::atomic<std::int64_t> sum_wait_ns{0};
    std::atomic<std::uint64_t> late_r{0};          // RTL reports (+axi_sw_late_r_report): read data missing at its deadline
    std::atomic<std::uint64_t> late_r_dev_wait{0}; // of those, waiting for a device access that needs the DUT
  };

  struct sync_a_t {
    std::uint32_t id;
    std::uint64_t addr;
    std::uint8_t len, size, burst, lock, cache, prot, qos, region, atop;
    std::uint64_t user;
  };

  struct sync_req_t {
    std::uint64_t clock;
    r_q_ptr_t r_ptr;
    bool aw_valid, w_valid, ar_valid;
    sync_a_t aw, ar;
    std::bitset<512> w_data;
    std::uint64_t w_strb;
    std::uint8_t w_last;
    std::atomic<bool>* done;
  };

  struct sync_poll_t {
    bool end;     // last poll of the import whatever the result (timeout)
    bool release; // this slave is the last one the import polls: its final poll closes the direct window
    bool* quiescent;
    std::atomic<bool>* done;
    sync_stats_t** stats_out;
  };

  struct late_r_t {
    std::uint64_t clock;
    std::uint64_t age;
    std::uint8_t dev;          // 1: its deadline flush returned "device exempt" (a device access was still in flight on the host)
    std::uint8_t* device_wait; // out: the read waits for a device access that needs the DUT
    std::atomic<bool>* done;
  };
};

template <typename W, typename AW, typename AR, typename RQ, typename BQ>
class axi_sw {

  template <typename T, typename... Args>
  void connect() {
    cvm::registry::messenger.connect<T>(
        loc_,
        [this](const T& v) {
          return this->process(v);
        });
    if constexpr (sizeof...(Args))
      connect<Args...>();
  }

  template <typename T, typename... Args>
  void connect_task() {
    cvm::registry::messenger.connect<T>(
        loc_,
        [this](T v) {
          auto* task = +[](axi_sw* axi, T t) -> cvm::messenger::task<void> { co_return co_await axi->process(t); };
          cvm::registry::messenger.fork(task, this, std::move(v));
        });
    if constexpr (sizeof...(Args))
      connect_task<Args...>();
  }

public:
  using r_q_ptr_t = axi_sw_defs::r_q_ptr_t;
  using b_q_ptr_t = axi_sw_defs::b_q_ptr_t;

  template <typename Q>
  struct ptr_t {
    const Q max_;
    const Q ptr_max_;
    Q rptr_;
    Q wptr_;
    uint64_t rptr_update_time_;

    // when wptr wraps to 0, 0 - rptr_ could underflow so add ptr_max_
    Q size() const { return static_cast<Q>(wptr_ + ptr_max_ - rptr_) % ptr_max_; }
    bool full() const { return size() >= max_; }
  };

private:
  // What I would really like to do instead, is pick a delay ahead-of-time and re-order
  // by randomizing this delay. This also means we wouldn't need to buffer like this. We
  // would also have much better guarantees.
  cvm::messenger::task<bool> pop_reorder_q(bool oldest) {

    if (!a_window_.size())
      co_return false;

    unsigned position = oldest ? 0 : cvm::rand::lcg::generate(a_window_.size());
    axi::id_t id = a_window_[position].id;
    bool w = a_window_[position].w;

    // check for same ID in queue, pick lowest number
    auto it = std::find_if(a_window_.begin(), a_window_.end(), [id, w](const auto& p) {
      return p.id == id and p.w == w;
    });

    position = std::distance(a_window_.begin(), it);
    axi::a_t aaa = *it;

    cvm::log(cvm::FULL, "[axi_sw] Picking position {} of {} a's\n", position, a_window_.size());

    if (aaa.w) {
      // stupid way to check write data is available
      unsigned prior_writes = 0;
      // TODO: change this to std:;reduce
      for (auto it = a_window_.begin(); it != (a_window_.begin() + position); ++it)
        if (it->w)
          prior_writes += (it->len + 1);

      size_t burst_len = aaa.len + 1;
      if ((prior_writes + burst_len) > w_window_.size()) {
        cvm::log(cvm::FULL, "[axi_sw] Insufficient write packets for burst_len={} in w window={}\n", burst_len, w_window_.size());
        co_return false;
      }

      a_window_.erase(it);
      co_await a(std::move(aaa));

      // we're guaranteed to not co_await in a() if aw, so this is safe to do
      auto it2 = w_window_.begin() + prior_writes;
      for (unsigned i = 0; i < burst_len; ++i) {
        axi::w_t ww = *it2;
        it2 = w_window_.erase(it2);
        co_await this->w(std::move(ww));
      }
    } else {
      a_window_.erase(it);
      co_await a(std::move(aaa));
    }

    co_return true;
  }

  // The device window [+axi_sw_device_addr_lo, +axi_sw_device_addr_hi): accesses that a sysmod device forwards back into
  // the DUT through axi_sw_mst. +axi_sw_device_addr2_lo/hi is an optional second window, used with the first.
  static bool is_device_addr(uint64_t addr) {
    if (FLAGS_axi_sw_device_addr_hi <= FLAGS_axi_sw_device_addr_lo)
      return false;
    return (addr >= FLAGS_axi_sw_device_addr_lo && addr < FLAGS_axi_sw_device_addr_hi) ||
           (addr >= FLAGS_axi_sw_device_addr2_lo && addr < FLAGS_axi_sw_device_addr2_hi);
  }

  cvm::messenger::task<void> process(const AW& aw) {
    cvm::log(cvm::FULL, "[axi_sw] aw: [id={}, addr={:#x}, size={}]\n", aw.id, aw.addr, aw.size);
    write_bytes_ = write_bytes_ + (1ull << aw.size);

    axi::a_t aa = axi::a_t{true, aw.id, aw.addr, aw.len, aw.size, axi::burst_t(aw.burst), aw.lock != 0,
                           axi::cache_mem_attr_t(aw.cache), aw.prot, aw.qos, aw.region, aw.atop, aw.user};

    if (FLAGS_axi_sw_reorder_window <= 1)
      co_await a(std::move(aa));
    else {
      a_window_.push_back(std::move(aa));
      if (a_window_.size() >= FLAGS_axi_sw_reorder_window)
        co_await pop_reorder_q(false);
    }
    all_resp();
    co_return;
  }

  cvm::messenger::task<void> process(const AR& ar) {
    cvm::log(cvm::FULL, "[axi_sw] ar: [id={}, addr={:#x}, size={}]\n", ar.id, ar.addr, ar.size);
    read_bytes_ = read_bytes_ + (1ull << ar.size);

    axi::a_t aa = axi::a_t{false, ar.id, ar.addr, ar.len, ar.size, axi::burst_t(ar.burst), ar.lock != 0,
                           axi::cache_mem_attr_t(ar.cache), ar.prot, ar.qos, ar.region, 0, ar.user};

    ++pending_reads_;
    if (FLAGS_axi_sw_reorder_window <= 1)
      co_await a(std::move(aa));
    else {
      a_window_.push_back(std::move(aa));
      if (a_window_.size() >= FLAGS_axi_sw_reorder_window)
        co_await pop_reorder_q(false);
    }
    all_resp();
    co_return;
  }

  cvm::messenger::task<void> process(const W& w) {
    cvm::log(cvm::FULL, "[axi_sw] w: [strb={:#x}, last={}]\n", w.strb, w.last);
    axi::data_t vdata = cvm::bitmanip::slice<decltype(w.data), axi::data_t>(w.data);
    axi::strb_t vstrb = cvm::bitmanip::slice<decltype(w.strb), axi::strb_t>(w.strb);

    axi::w_t ww = axi::w_t(vdata, vstrb, w.last);

    if (FLAGS_axi_sw_reorder_window <= 1)
      co_await this->w(std::move(ww));
    else {
      w_window_.push_back(ww);
      if (a_window_.size() >= FLAGS_axi_sw_reorder_window)
        co_await pop_reorder_q(false);
    }
    all_resp();
    co_return;
  }

  // ---- +axi_sw_sync ----
  template <typename D>
  static void sync_set_bits(D& d, const std::bitset<512>& s) {
    if constexpr (std::is_integral_v<D>) {
      d = static_cast<D>((s & std::bitset<512>(~0ull)).to_ullong());
    } else {
      for (std::size_t i = 0; i < d.size() && i < s.size(); ++i)
        d[i] = s[i];
    }
  }

  // The requests of one clock, in a fixed order (AW, W, AR), each started exactly as its streaming message would be
  // (own task, resumed inline by fork). Runs on the messenger thread; the DPI thread waits on m.done and then polls.
  void sync_req(const axi_sw_defs::sync_req_t& m) {
    struct _t {
      std::atomic<bool>& d;
      _t(std::atomic<bool>& d) : d(d) {}
      ~_t() {
        d = true;
        d.notify_one();
      }
    } _(*m.done);

    // While the import holds the emulator, read data is pushed by the polls on this thread, not the callback thread.
    sync_hold_ = true;
    axi::open_direct_window();
    if (m.clock > r_dpi_fifo_.rptr_update_time_) {
      r_dpi_fifo_.rptr_update_time_ = m.clock;
      r_dpi_fifo_.rptr_ = m.r_ptr;
    }
    if (m.aw_valid) {
      AW aw{};
      aw.location = static_cast<decltype(aw.location)>(loc_);
      aw.id = static_cast<decltype(aw.id)>(m.aw.id);
      aw.addr = static_cast<decltype(aw.addr)>(m.aw.addr);
      aw.len = static_cast<decltype(aw.len)>(m.aw.len);
      aw.size = static_cast<decltype(aw.size)>(m.aw.size);
      aw.burst = static_cast<decltype(aw.burst)>(m.aw.burst);
      aw.lock = static_cast<decltype(aw.lock)>(m.aw.lock);
      aw.cache = static_cast<decltype(aw.cache)>(m.aw.cache);
      aw.prot = static_cast<decltype(aw.prot)>(m.aw.prot);
      aw.qos = static_cast<decltype(aw.qos)>(m.aw.qos);
      aw.region = static_cast<decltype(aw.region)>(m.aw.region);
      aw.atop = static_cast<decltype(aw.atop)>(m.aw.atop);
      aw.user = static_cast<decltype(aw.user)>(m.aw.user);
      // The forwarding device (mmr_txn_router) takes this record when it serves the access (+axi_sw_mst_sync).
      if (is_device_addr(m.aw.addr))
        axi::record_device_accept(m.aw.addr, true, m.clock);
      auto* task = +[](axi_sw* self, AW a) -> cvm::messenger::task<void> { co_return co_await self->process(a); };
      cvm::registry::messenger.fork(task, this, std::move(aw));
    }
    if (m.w_valid) {
      W w{};
      w.location = static_cast<decltype(w.location)>(loc_);
      sync_set_bits(w.data, m.w_data);
      w.strb = static_cast<decltype(w.strb)>(m.w_strb);
      w.last = static_cast<decltype(w.last)>(m.w_last);
      auto* task = +[](axi_sw* self, W ww) -> cvm::messenger::task<void> { co_return co_await self->process(ww); };
      cvm::registry::messenger.fork(task, this, std::move(w));
    }
    if (m.ar_valid) {
      AR ar{};
      ar.location = static_cast<decltype(ar.location)>(loc_);
      ar.id = static_cast<decltype(ar.id)>(m.ar.id);
      ar.addr = static_cast<decltype(ar.addr)>(m.ar.addr);
      ar.len = static_cast<decltype(ar.len)>(m.ar.len);
      ar.size = static_cast<decltype(ar.size)>(m.ar.size);
      ar.burst = static_cast<decltype(ar.burst)>(m.ar.burst);
      ar.lock = static_cast<decltype(ar.lock)>(m.ar.lock);
      ar.cache = static_cast<decltype(ar.cache)>(m.ar.cache);
      ar.prot = static_cast<decltype(ar.prot)>(m.ar.prot);
      ar.qos = static_cast<decltype(ar.qos)>(m.ar.qos);
      ar.region = static_cast<decltype(ar.region)>(m.ar.region);
      ar.user = static_cast<decltype(ar.user)>(m.ar.user);
      if (is_device_addr(m.ar.addr))
        axi::record_device_accept(m.ar.addr, false, m.clock);
      auto* task = +[](axi_sw* self, AR a) -> cvm::messenger::task<void> { co_return co_await self->process(a); };
      cvm::registry::messenger.fork(task, this, std::move(ar));
    }
  }

  // The transaction in the model cannot finish without the DUT running: an access forwarded back into the DUT
  // (mmr_txn_router). With a device window configured that is an address in the window; other device-attribute
  // accesses are served by the host and are waited for. Without a window, any device-attribute access.
  bool sync_active_needs_dut() const {
    if (FLAGS_axi_sw_device_addr_hi > FLAGS_axi_sw_device_addr_lo)
      return is_device_addr(axi_->active_addr());
    return axi_->active_dev_attr();
  }

  // One quiescence poll (messenger thread, emulator stopped in axi_sw_sync_req): move finished model data to r_q_,
  // push everything queued to the RTL (waiting for a callback-thread push in progress), and report whether anything is
  // left that the host can still finish on its own.
  void process(const axi_sw_defs::sync_poll_t& m) {
    struct _t {
      std::atomic<bool>& d;
      _t(std::atomic<bool>& d) : d(d) {}
      ~_t() {
        d = true;
        d.notify_one();
      }
    } _(*m.done);

    *m.stats_out = &sync_stats_;
    sync_stats_.polls.fetch_add(1);
    r_resp();
    // Push from this thread, as the flush handler does. try_lock only: if the callback thread is inside a push (data
    // that became ready outside a sync import, e.g. a device read), its export call may not complete while this
    // import holds the emulator, so waiting for it here could never end. Stop waiting instead (counted).
    bool mutex_busy = false;
    {
      std::unique_lock<std::mutex> l{r_dpi_mutex_, std::defer_lock};
      if (l.try_lock()) {
        cvm::registry::callbacks.call(loc_, [this] {
          while (r_dpi()) {
          }
        });
      } else {
        mutex_busy = true;
      }
    }
    const bool fifo_blocked = r_dpi_fifo_.full() && axi_->r_q_size() > 0;
    const bool model_busy = axi_->burst_active();
    const bool needs_dut = model_busy && sync_active_needs_dut();
    const bool data_left = axi_->r_q_size() > 0 && !fifo_blocked;
    *m.quiescent = mutex_busy || (!data_left && (!model_busy || needs_dut));
    if (*m.quiescent) {
      if (mutex_busy)
        sync_stats_.ret_mutex.fetch_add(1);
      else if (needs_dut)
        sync_stats_.ret_dut.fetch_add(1);
      if (fifo_blocked)
        sync_stats_.ret_fifo_full.fetch_add(1);
    }
    if (*m.quiescent || m.end) {
      // The import is about to return: from here on read data is pushed by the callback thread again (r_resp), and
      // anything this poll could not push is handed to it now.
      sync_hold_ = false;
      if (m.release)
        axi::close_direct_window();
      bool queued;
      {
        std::lock_guard<std::mutex> l(r_q_mutex_);
        queued = !r_q_.empty();
      }
      if (queued && !FLAGS_axi_sw_read_no_callbacks) {
        cvm::registry::callbacks.push(
            loc_,
            [this]() {
              std::lock_guard<std::mutex> l(r_dpi_mutex_);
              while (r_dpi()) {
              }
            });
      }
    }
  }

  static constexpr std::uint64_t kLateRLogMax = 100;
  // Messenger thread, emulator stopped in axi_sw_late_r. A read waits for the DUT when its deadline flush was device
  // exempt, a device access is in flight, or the transaction in the model is a forwarded (device-window) access.
  void process(const axi_sw_defs::late_r_t& m) {
    struct _t {
      std::atomic<bool>& d;
      _t(std::atomic<bool>& d) : d(d) {}
      ~_t() {
        d = true;
        d.notify_one();
      }
    } _(*m.done);

    const bool dev = (m.dev & 1) || axi_->device_accesses_in_flight() > 0 ||
                     (axi_->burst_active() && sync_active_needs_dut());
    *m.device_wait = dev;
    const std::uint64_t n = sync_stats_.late_r.fetch_add(1) + 1;
    if (dev)
      sync_stats_.late_r_dev_wait.fetch_add(1);
    if ((FLAGS_axi_sw_late_r_report || !dev) && n <= kLateRLogMax)
      cvm::log(cvm::NONE, "[axi_sw_late_r] {} clock={} ar_clock={} age={} device_wait={}\n", name_, m.clock,
               m.clock - m.age, m.age, +dev);
  }

  void process(const RQ& r_q_ptr) {
    cvm::log(cvm::FULL, "[axi_sw] r_q_ptr: [rptr={} clock={}]\n", r_q_ptr.r_ptr, r_q_ptr.clock);
    if (r_q_ptr.clock > r_dpi_fifo_.rptr_update_time_) {
      r_dpi_fifo_.rptr_update_time_ = r_q_ptr.clock;
      r_dpi_fifo_.rptr_ = r_q_ptr.r_ptr;
      r_resp();
    }
  }

  void process(const BQ& b_q_ptr) {
    cvm::log(cvm::FULL, "[axi_sw] b_q_ptr: [bptr={} clock={}]\n", b_q_ptr.r_ptr, b_q_ptr.clock);
    if (b_q_ptr.clock > b_dpi_fifo_.rptr_update_time_) {
      b_dpi_fifo_.rptr_update_time_ = b_q_ptr.clock;
      b_dpi_fifo_.rptr_ = b_q_ptr.r_ptr;
      b_resp();
    }
  }

  void process(const axi_sw_defs::r_q_ptr_blocking_update_t& r_q_ptr) {
    struct _t {
      std::atomic<bool>& d;
      _t(std::atomic<bool>& d) : d(d) {}
      ~_t() {
        d = true;
        d.notify_one();
      }
    } _(*r_q_ptr.done);

    // It's possible that we flush on the same cycle due to a normal rptr update.
    // We allow this to pass on sim since we would flush it on the same cycle, but on zebu
    // we would almost certainly timeout, so we return an error.
    if (pending_reads_ == 0 and not FLAGS_cb_async) {
      *r_q_ptr.successful = true;
      return;
    }

    cvm::log(cvm::FULL, "[axi_sw] r_q_ptr_blocking_update: [rptr={} clock={}]\n", r_q_ptr.r_ptr, r_q_ptr.clock);
    assert(r_q_ptr.clock > r_dpi_fifo_.rptr_update_time_);
    r_dpi_fifo_.rptr_update_time_ = r_q_ptr.clock;
    r_dpi_fifo_.rptr_ = r_q_ptr.r_ptr;
    r_resp();

    *r_q_ptr.successful = false;
    std::unique_lock<std::mutex> l{r_dpi_mutex_, std::defer_lock};
    if (!l.try_lock())
      return;
    int sent = 0;
    cvm::registry::callbacks.call(
        loc_,
        [this, &sent] {
          while (r_dpi())
            sent++;
        });
    // A device-attribute (MMR/IO) access completes via a sysmod round trip
    // (possibly through the DUT), so its latency is not governed by the
    // memory read-latency model; reporting success keeps the SV-side
    // fixed-latency policing from flagging it as a violation.
    const bool device_access_pending = sent == 0 && axi_->device_accesses_in_flight() > 0;
    if (sent || device_access_pending) {
      r_q_rptr_blocking_update_consecutive_spurious_calls_ = 0;
    } else {
      r_q_rptr_blocking_update_consecutive_spurious_calls_++;
    }

    if (FLAGS_axi_sw_read_consecutive_spurious_calls_allowed >= 0 && r_q_rptr_blocking_update_consecutive_spurious_calls_ > FLAGS_axi_sw_read_consecutive_spurious_calls_allowed) {
      cvm::log(cvm::ERROR, "[axi_sw] no dpis sent in blocking read data update {} after {} failed attempts\n", r_q_ptr.clock, r_q_rptr_blocking_update_consecutive_spurious_calls_);
    }
    *r_q_ptr.successful = sent != 0 || device_access_pending;
    *r_q_ptr.device_exempt = device_access_pending;
  }

  cvm::messenger::task<void> process(const axi_sw_defs::reorder_q_flush_t&) {
    if (a_window_.size() != 0) {
      co_await pop_reorder_q(true);
      all_resp();
    }
  }

  void r_resp() {
    while (!r_dpi_fifo_.full()) {
      auto [valid, result] = axi_->r(false);
      if (!valid)
        break;
      --pending_reads_;
      cvm::log(cvm::FULL, "[axi_sw] r_resp: [r_q dequeue valid={} wptr={} rptr={}]\n", valid, r_dpi_fifo_.wptr_, r_dpi_fifo_.rptr_);
      r_dpi_fifo_.wptr_ = (r_dpi_fifo_.wptr_ + 1) % r_dpi_fifo_.ptr_max_;
      {
        std::lock_guard<std::mutex> l(r_q_mutex_);
        r_q_.emplace(std::move(result));
      }

      if (!FLAGS_axi_sw_read_no_callbacks && !sync_hold_) {
        cvm::registry::callbacks.push(
            loc_,
            [this]() {
              std::lock_guard<std::mutex> l(r_dpi_mutex_);
              r_dpi();
            });
      }
    }
  }

  void b_resp() {
    if (FLAGS_axi_sw_fast_write_response)
      return;

    while (!b_dpi_fifo_.full()) {
      // We don't need this, this is more for future-proofing if writes ever becomes a coroutine
      auto [valid, result] = axi_->b();
      if (!valid)
        break;
      cvm::log(cvm::FULL, "[axi_sw] b_resp: [b_q dequeue wptr={} rptr={}]\n", b_dpi_fifo_.wptr_, b_dpi_fifo_.rptr_);
      b_dpi_fifo_.wptr_ = (b_dpi_fifo_.wptr_ + 1) % b_dpi_fifo_.ptr_max_;
      {
        std::lock_guard<std::mutex> l(b_q_mutex_);
        b_q_.emplace(std::move(result));
      }

      cvm::registry::callbacks.push(
          loc_,
          [this]() {
            std::lock_guard<std::mutex> l(b_dpi_mutex_);
            b_dpi();
          });
    }
  }

  void all_resp() {
    r_resp();
    b_resp();
  };

  void reset_ptrs() {
    cvm::log(cvm::HIGH, "[axi_sw] reset_ptrs loc={}\n", loc_);
    r_dpi_fifo_.rptr_ = 0;
    r_dpi_fifo_.wptr_ = 0;
    r_dpi_fifo_.rptr_update_time_ = 0;

    b_dpi_fifo_.rptr_ = 0;
    b_dpi_fifo_.wptr_ = 0;
    b_dpi_fifo_.rptr_update_time_ = 0;

    if (axi_) {
      axi_->reset();
    }
  }

  cvm::topology::loc_t loc_;
  unsigned id_;
  std::string name_;
  size_t id_width_;
  size_t data_width_;
  size_t strb_width_;

  ptr_t<r_q_ptr_t> r_dpi_fifo_;
  int r_q_rptr_blocking_update_consecutive_spurious_calls_ = 0;
  std::queue<axi::r_t> r_q_;
  std::mutex r_q_mutex_;
  std::mutex r_dpi_mutex_;

  bool r_dpi() {
    axi::r_t r;
    {
      std::lock_guard<std::mutex> l(r_q_mutex_);
      if (r_q_.empty())
        return false;
      r = r_q_.front();
      r_q_.pop();
    }

    std::string d;
    for (int i = 0; i < int(data_width_ / 8); i++)
      d += fmt::format("{:02x}", r.data[i]);
    cvm::log(cvm::FULL, "[axi_sw] axi_sw_r_{}: id={}, last={}, data={}\n", data_width_ / 8, r.id, r.last, d);

    uint16_t latency = cvm::rand::lcg::generate<uint64_t>(add_latency_max_ - add_latency_min_) + add_latency_min_;

    switch (data_width_) {
    case 64:
      _axi_sw::axi_sw_r_8(r.id, r.resp, r.data.data(), r.last, latency);
      break;
    case 128:
      _axi_sw::axi_sw_r_16(r.id, r.resp, r.data.data(), r.last, latency);
      break;
    case 256:
      _axi_sw::axi_sw_r_32(r.id, r.resp, r.data.data(), r.last, latency);
      break;
    case 512:
      _axi_sw::axi_sw_r_64(r.id, r.resp, r.data.data(), r.last, latency);
      break;
    default:
      cvm::log(cvm::ERROR, "[axi_sw] unsupported data width for axi_sw\n");
    }

    return true;
  }

  ptr_t<b_q_ptr_t> b_dpi_fifo_;
  std::queue<axi::b_t> b_q_;
  std::mutex b_q_mutex_;
  std::mutex b_dpi_mutex_;

  bool b_dpi() {
    axi::b_t b;
    {
      std::lock_guard<std::mutex> l(b_q_mutex_);
      if (b_q_.empty())
        return false;
      b = b_q_.front();
      b_q_.pop();
    }

    cvm::log(cvm::FULL, "[axi_sw] axi_sw_b: id={}\n", b.id);

    uint8_t latency = cvm::rand::lcg::generate<uint64_t>(add_latency_max_ - add_latency_min_) + add_latency_min_;
    _axi_sw::axi_sw_b(b.id, b.resp, latency);
    return true;
  }

  std::vector<axi::a_t> a_window_;
  std::vector<axi::w_t> w_window_;

  axi* axi_;

  uint64_t read_bytes_;
  uint64_t write_bytes_;

  uint16_t add_latency_min_ = 0;
  uint16_t add_latency_max_ = 1;

  uint64_t pending_reads_ = 0;

  axi_sw_defs::sync_stats_t sync_stats_;
  bool sync_hold_ = false; // messenger thread only: an axi_sw_sync_req import is holding the emulator

public:
  axi_sw(cvm::topology::loc_t loc, unsigned id)
      : loc_(loc), id_(id), name_(_axi_sw::string_to_lower(cvm::topology::name(loc_)) + std::to_string(id)),
        id_width_(cvm::topology::attr(loc_, "ID_WIDTH").second),
        data_width_(cvm::topology::attr(loc_, "DATA_WIDTH").second),
        strb_width_(cvm::topology::attr(loc_, "STRB_WIDTH").second),
        r_dpi_fifo_(cvm::topology::attr(loc, "R_Q_MAX").second, cvm::topology::attr(loc, "R_Q_PTR_MAX").second, 0, 0, 0),
        b_dpi_fifo_(cvm::topology::attr(loc, "B_Q_MAX").second, cvm::topology::attr(loc, "B_Q_PTR_MAX").second, 0, 0, 0),
        read_bytes_(0), write_bytes_(0) {

    _axi_sw::axi_sw_destroyed = false;

    auto data_width = cvm::topology::attr(loc, "DATA_WIDTH").second;
    axi_ = new axi(data_width, loc, name_);
    cvm::registry::messenger.connect<axi_sw_reset_t>(
        loc_,
        [this](const auto&) { return this->reset_ptrs(); });

    std::tie(std::ignore, add_latency_min_, add_latency_max_) = _axi_sw::get_uint64_pair(FLAGS_axi_sw_add_response_latency_range);

    bool random_latency = add_latency_min_ != 0 or add_latency_max_ != 1 or FLAGS_axi_sw_reorder_window != 0;
    if (FLAGS_axi_sw_read_latency_fixed and random_latency)
      cvm::log(cvm::ERROR, "can't specify both fixed latency and randomized latency options (add response latency, reorder window)\n");

    if (FLAGS_axi_sw_read_latency_max and random_latency)
      cvm::log(cvm::ERROR, "can't specify both max latency and randomized latency options (add response latency, reorder window)\n");

    if (FLAGS_axi_sw_fast_write_response and random_latency)
      cvm::log(cvm::ERROR, "can't specify both fast write response and randomized latency options (add response latency, reorder window)\n");

    connect_task<W, AW, AR, axi_sw_defs::reorder_q_flush_t>();

    connect<RQ, BQ, axi_sw_defs::r_q_ptr_blocking_update_t, axi_sw_defs::sync_poll_t, axi_sw_defs::late_r_t>();
    cvm::registry::messenger.connect<axi_sw_defs::sync_req_t>(
        loc_,
        [this](const axi_sw_defs::sync_req_t& v) { this->sync_req(v); });
    // +axi_sw_mst_sync: a master response import holds read data for the polls exactly as this port's own import does.
    if (FLAGS_axi_sw_sync) {
      axi::register_sync_slave(loc_, [this] { sync_hold_ = true; });
      if (FLAGS_axi_sw_device_addr_hi > FLAGS_axi_sw_device_addr_lo)
        axi::set_sync_window_ok();
    }
    axi::register_xtor(axi::xtor_t::SLAVE, loc_);
  }

  ~axi_sw() {
    axi::unregister_xtor(axi::xtor_t::SLAVE, loc_);
    axi::unregister_sync_slave(loc_);

    cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}_read_bytes\": {}}}\n", name_, read_bytes_);
    cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}_write_bytes\": {}}}\n", name_, write_bytes_);
    if (FLAGS_axi_sw_sync) {
      const auto& s = sync_stats_;
      const uint64_t c = s.calls.load();
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}_sync_calls\": {}}}\n", name_, c);
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}_sync_polls\": {}}}\n", name_, s.polls.load());
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}_sync_timeouts\": {}}}\n", name_, s.timeouts.load());
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}_sync_ret_dut\": {}}}\n", name_, s.ret_dut.load());
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}_sync_ret_fifo_full\": {}}}\n", name_, s.ret_fifo_full.load());
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}_sync_ret_mutex\": {}}}\n", name_, s.ret_mutex.load());
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}_sync_mean_wait_us\": {:.1f}}}\n", name_,
               c ? s.sum_wait_ns.load() / 1e3 / c : 0.0);
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}_sync_max_wait_us\": {:.1f}}}\n", name_, s.max_wait_ns.load() / 1e3);
      if (s.timeouts.load() || s.ret_mutex.load() || s.ret_fifo_full.load())
        cvm::log(cvm::NONE, "Warning: [{}] +axi_sw_sync: {} timeouts, {} mutex returns, {} full-queue returns; read delivery was host-timed for those imports\n",
                 name_, s.timeouts.load(), s.ret_mutex.load(), s.ret_fifo_full.load());
    }
    if (FLAGS_axi_sw_late_r_report || FLAGS_axi_sw_sync) {
      const uint64_t late = sync_stats_.late_r.load(), dev = sync_stats_.late_r_dev_wait.load();
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}_late_r\": {}}}\n", name_, late);
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}_late_r_device_wait\": {}}}\n", name_, dev);
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}_late_r_other\": {}}}\n", name_, late - dev);
    }

    if (axi_) {
      delete axi_;
      axi_ = nullptr;
    }
    _axi_sw::axi_sw_destroyed = true;
  }

  cvm::messenger::task<void> a(const axi::a_t& p) {
    co_await axi_->a(std::forward<const axi::a_t>(p));
    co_return;
  }

  cvm::messenger::task<void> w(axi::w_t&& p) {
    co_await axi_->w(std::forward<axi::w_t>(p));
    co_return;
  }

  void r();

  axi::data_width_t data_width() const { return axi_->data_width(); }
  axi::strobe_width_t strobe_width() const { return axi_->strobe_width(); }
};
