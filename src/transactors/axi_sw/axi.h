// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

#pragma once
#include <string>
#include <cinttypes>
#include "safe_queue.h"
#include <algorithm>
#include <atomic>
#include <deque>
#include <iostream>
#include <functional>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include "transactor.h"
#include "bus_error_list.h"
#include "cvm/bitmanip.hpp"
#include "cvm/messenger.hpp"

class axi : public transactor {

public:
  typedef std::uint32_t id_t;
  typedef std::uint64_t addr_t;
  typedef std::uint8_t len_t;
  typedef std::uint8_t sz_t;
  typedef std::uint32_t seqid_t;

  typedef enum : std::uint8_t {
    BURST_FIXED,
    BURST_INCR,
    BURST_WRAP,
  } burst_t;
  typedef enum : std::uint8_t {
    RESP_OKAY,
    RESP_EXOKAY,
    RESP_SLVERR,
    RESP_DECERR,
  } resp_t;
  typedef std::uint8_t datum_t;
  typedef std::uint8_t strbum_t;
  typedef std::vector<datum_t> data_t;
  typedef std::vector<bool> strb_t;
  typedef std::uint32_t data_width_t;
  typedef data_width_t strobe_width_t;
  typedef std::uint8_t last_t;
  typedef std::uint16_t beat_t;

  typedef enum {
    NON_ATOMIC,
    ATOMIC_STORE,
    ATOMIC_LOAD,
    ATOMIC_SWAP,
    ATOMIC_COMPARE,
  } atop_transaction;

  typedef enum {
    ATOP_ADD,
    ATOP_CLR,
    ATOP_EOR,
    ATOP_SET,
    ATOP_SMAX,
    ATOP_SMIN,
    ATOP_UMAX,
    ATOP_UMIN,
    ATOP_INVALID,
  } atop_operation;

  typedef enum {
    DEV_NBUF,
    DEV_BUF,
    NC_NBUF,
    NC_BUF,
    WT_NA,
    WT_RA,
    WT_WA,
    WT_RWA,
    WB_NA,
    WB_RA,
    WB_WA,
    WB_RWA,
  } cache_mem_attr_t;

  typedef std::uint8_t prot_t;
  typedef std::uint8_t qos_t;
  typedef std::uint8_t region_t;
  typedef std::uint8_t user_t;

  struct atop_t {
    atop_transaction transaction;
    atop_operation operation;
    atop_t(std::uint8_t raw) : transaction(
                                   atop_transaction(
                                       raw >> 4 == 3 ? ((raw >> 4) + (raw & 1)) : raw >> 4)),
                               operation(atop_operation(raw & 0xf)) {}
  };

  struct a_no_id_t {
    bool w;
    addr_t addr;
    sz_t size;
    len_t len = len_t(0);
    burst_t burst = axi::BURST_INCR;
    bool lock = false;
    cache_mem_attr_t cache = cache_mem_attr_t(0);
    prot_t prot = prot_t(0);
    qos_t qos = qos_t(0);
    region_t region = region_t(0);
    atop_t atop = atop_t(0);
    user_t user = user_t(0);
    bool exp_err_rsp = false;
    bool allow_decerr_resp = false;
    bool allow_slverr_resp = false;
    seqid_t seqid = seqid_t(0);
    bool is_manual_id = false;
    id_t manual_id = id_t(0);
    // axi_sw slave accept clock of the device-window access this request forwards (0 = none); see +axi_sw_mst_sync.
    uint64_t accept_clock = 0;

    a_no_id_t(const bool& w, const addr_t& addr, const sz_t& size) : w(w), addr(addr), size(size) {}
    a_no_id_t(const addr_t& addr, const sz_t& size) : addr(addr), size(size) {}
    a_no_id_t(const addr_t& addr, const sz_t& size, const bool& exp_err_rsp) : addr(addr), size(size), exp_err_rsp(exp_err_rsp) {}
    a_no_id_t(const addr_t& addr, const sz_t& size, const user_t& user) : addr(addr), size(size), user(user) {}
    a_no_id_t(const addr_t& addr, const sz_t& size, const user_t& user, const bool& exp_err_rsp) : addr(addr), size(size), user(user), exp_err_rsp(exp_err_rsp) {}
    a_no_id_t(const addr_t& addr, const sz_t& size, const seqid_t& seqid) : addr(addr), size(size), seqid(seqid) {}
    a_no_id_t(const addr_t& addr, const sz_t& size, const bool& exp_err_rsp, const seqid_t& seqid) : addr(addr), size(size), exp_err_rsp(exp_err_rsp), seqid(seqid) {}
    a_no_id_t(const addr_t& addr, const sz_t& size, const user_t& user, const seqid_t& seqid) : addr(addr), size(size), user(user), seqid(seqid) {}
    a_no_id_t(const addr_t& addr, const sz_t& size, const user_t& user, const bool& exp_err_rsp, const seqid_t& seqid) : addr(addr), size(size), user(user), exp_err_rsp(exp_err_rsp), seqid(seqid) {}
    a_no_id_t() = default;
    a_no_id_t(a_no_id_t&&) = default;
    a_no_id_t& operator=(a_no_id_t&&) = default;
    a_no_id_t(const a_no_id_t&) = default;
    a_no_id_t& operator=(const a_no_id_t&) = default;
  };

  struct a_t {
    bool w;
    id_t id;
    addr_t addr;
    len_t len = len_t(0);
    sz_t size;
    burst_t burst = axi::BURST_INCR;
    bool lock = false;
    cache_mem_attr_t cache = cache_mem_attr_t(0);
    prot_t prot = prot_t(0);
    qos_t qos = qos_t(0);
    region_t region = region_t(0);
    atop_t atop = atop_t(0);
    user_t user = user_t(0);
    bool exp_err_rsp = false;
    bool allow_decerr_resp = false;
    bool allow_slverr_resp = false;
    seqid_t seqid = seqid_t(0);
    uint64_t accept_clock = 0;

    a_t(const bool& w, const id_t& id, const addr_t& addr, const len_t& len, const sz_t& size, const burst_t& burst, const bool& lock,
        const cache_mem_attr_t& cache, const prot_t& prot, const qos_t& qos, const region_t& region, const atop_t& atop, const user_t& user) : w(w), id(id), addr(addr), len(len), size(size), burst(burst), lock(lock), cache(cache), prot(prot), qos(qos), region(region), atop(atop), user(user) {}
    a_t(const bool& w, const addr_t& addr, const sz_t& size) : w(w), addr(addr), size(size) {}
    a_t(const a_no_id_t& a) : w(a.w), addr(a.addr), len(a.len), size(a.size), burst(a.burst), lock(a.lock),
                              cache(a.cache), prot(a.prot), qos(a.qos), region(a.region), atop(a.atop), user(a.user), exp_err_rsp(a.exp_err_rsp), allow_decerr_resp(a.allow_decerr_resp), allow_slverr_resp(a.allow_slverr_resp), seqid(a.seqid), accept_clock(a.accept_clock) {}
    a_t() = default;
    a_t(a_t&&) = default;
    a_t& operator=(a_t&&) = default;
    a_t(const a_t&) = default;
    a_t& operator=(const a_t&) = default;
  };

  struct w_t {
    data_t data;
    strb_t strb;
    last_t last;

    w_t(const data_t& data, const strb_t& strb, const last_t& last) : data(data), strb(strb), last(last) {}
    w_t() = default;
    w_t(w_t&&) = default;
    w_t& operator=(w_t&&) = default;
    w_t(const w_t&) = default;
    w_t& operator=(const w_t&) = default;
  };

  struct r_t {
    id_t id;
    resp_t resp;
    data_t data;
    last_t last;

    r_t(const id_t& id, const resp_t& resp, const data_t& data, const last_t& last) : id(id), resp(resp), data(data), last(last) {}
    r_t() = default;
    r_t(r_t&&) = default;
    r_t& operator=(r_t&&) = default;
    r_t(const r_t&) = default;
    r_t& operator=(const r_t&) = default;
  };

  struct b_t {
    id_t id;
    resp_t resp;
    b_t(const id_t& id, const resp_t& resp) : id(id), resp(resp) {}
    b_t() = default;
    b_t(b_t&&) = default;
    b_t& operator=(b_t&&) = default;
    b_t(const b_t&) = default;
    b_t& operator=(const b_t&) = default;
  };

private:
  std::string tag_;
  const data_width_t data_width_;

  // to/from RTL
  SafeQueue<a_t> a_q_;
  SafeQueue<w_t> w_q_;
  SafeQueue<r_t> r_q_;
  SafeQueue<b_t> b_q_;

  cvm::messenger::task<void> operator()();
  void atop_modify_write_data(const atop_t& atop, const data_t& read_data, data_t& write_data, const len_t& len);
  bool atop_compare_write_data(data_t& read_data, data_t& write_data, strb_t& write_strb, const len_t& op_bytes, const data_width_t& swap_index);
  void setup_error_lists();

  enum access_type : size_t {
    READ = 0,
    WRITE = 1,
    NUM_ACCESS_TYPES
  };

  bus_error_list<0> hang_list_;
  bus_error_list<NUM_ACCESS_TYPES> slverr_list_;
  bus_error_list<NUM_ACCESS_TYPES> decerr_list_;

  // Beats of a read burst that carry an injected error response
  enum class err_beat_t {
    LAST,
    FIRST,
    ALL,
    ADDR,
    RANDOM,
  };
  err_beat_t err_beat_{err_beat_t::LAST};

  // Error ranges hit by one read burst. Their counters advance once, after the
  // last beat, so every beat of the burst is judged against the same state.
  struct read_error_ranges {
    std::vector<addr_t> slverr;
    std::vector<addr_t> decerr;
  };
  resp_t read_error_resp(addr_t addr, read_error_ranges& hit);
  void advance_read_error_counts(const read_error_ranges& hit);
  std::optional<std::uint64_t> random_beat_seed_;

  int num_slverr_resp_{0};
  int num_decerr_resp_{0};
  bool error_en_{true};
  // Held from AW dequeue through the matching B so one operator() consumes W beats in AW order.
  bool burst_active_{false};
  // The transaction burst_active_ refers to (+axi_sw_sync: tells whether the host can finish it without the DUT).
  addr_t active_addr_{0};
  bool active_dev_attr_{false};

  // Device-attribute (MMR/IO) accesses route through sysmod devices and can
  // round-trip through the DUT, so their completion time is not bounded by
  // the memory model's read latency contract.
  std::atomic<int> device_accesses_in_flight_{0};

public:
  axi(const data_width_t& data_width, const cvm::topology::loc_t loc, const std::string& tag);
  axi(axi&&) = delete;
  axi& operator=(axi&&) = delete;
  axi(const axi&) = delete;
  axi& operator=(const axi&) = delete;
  ~axi();

  CVM_MESSENGER_procedure_call(configure_error_rpc, void());
  CVM_MESSENGER_procedure_call(enable_error_rpc, void());
  CVM_MESSENGER_procedure_call(disable_error_rpc, void());
  CVM_MESSENGER_procedure_call(check_error_rpc, bool(addr_t, size_t&));
  void configure_error();
  void enable_error();
  void disable_error();
  bool check_error(addr_t addr, size_t& count);

  data_width_t data_width() const { return data_width_; }
  strobe_width_t strobe_width() const { return data_width() / 8; }
  int device_accesses_in_flight() const { return device_accesses_in_flight_.load(std::memory_order_relaxed); }

  // +axi_sw_sync: read data the model has finished and axi_sw has not taken yet.
  size_t r_q_size() { return r_q_.size(); }

  // +axi_sw_sync (messenger thread only): a transaction is in the model (dequeued, its read/write not finished yet),
  // and its address / whether it has a device AxCACHE attribute.
  bool burst_active() const { return burst_active_; }
  addr_t active_addr() const { return active_addr_; }
  bool active_dev_attr() const { return active_dev_attr_; }

  // Slave accept clocks of accesses in the +axi_sw_device_addr_lo/hi window, consumed by the device that forwards them
  // (mmr_txn_router) so axi_sw_mst can tell a forwarded device-window access from its other requests
  // (+axi_sw_mst_sync). axi_sw records each one inside the access's axi_sw_sync_req import, before it dispatches the
  // access, so the record always exists when the forwarding device takes it. Records are keyed by (address,
  // read/write) and consumed oldest first per key. Only the first beat of a burst and the write half of an atomic have
  // a record: later beats and the atomic's read go out as non-forwarded requests ([axi_sw_mst_other] lines).
  struct device_accept_t {
    addr_t addr;
    bool write;
    uint64_t clock;
  };

  static void record_device_accept(addr_t addr, bool write, uint64_t clock) {
    std::lock_guard<std::mutex> l(device_accept_mutex_);
    if (device_accepts_.size() >= 1024)
      device_accepts_.pop_front();
    device_accepts_.push_back(device_accept_t{addr, write, clock});
  }

  // Returns the accept clock of the oldest recorded access to (addr, write) and removes only that record; 0 if none
  // (access outside the device window, or not from an axi_sw slave).
  static uint64_t take_device_accept(addr_t addr, bool write) {
    std::lock_guard<std::mutex> l(device_accept_mutex_);
    auto it = std::find_if(device_accepts_.begin(), device_accepts_.end(),
                           [addr, write](const device_accept_t& e) { return e.addr == addr && e.write == write; });
    if (it == device_accepts_.end())
      return 0;
    uint64_t clock = it->clock;
    device_accepts_.erase(it);
    return clock;
  }

  static void clear_device_accepts() {
    std::lock_guard<std::mutex> l(device_accept_mutex_);
    device_accepts_.clear();
  }

private:
  static inline std::mutex device_accept_mutex_;
  static inline std::deque<device_accept_t> device_accepts_;

public:
  // +axi_sw_mst_sync: hooks between axi_sw (slave, +axi_sw_sync) and axi_sw_mst, kept here so that neither library
  // depends on the other.
  //   emu_held_: number of blocking imports (axi_sw_sync_req, axi_sw_mst_sync_rsp) currently holding the emulator.
  //     While it is > 0 the DUT clock is stopped, so an export called from the messenger thread lands on a clock that
  //     depends only on the DUT.
  //   direct window (messenger thread only): open from the handler of a blocking import to the handler of that
  //     import's last poll. emu_held_ alone can still read > 0 on the messenger thread after the last poll, while the
  //     DPI thread is returning from the import; a push made then would land on a host-timed clock.
  //   sync_window_ok_: an axi_sw slave runs +axi_sw_sync with a device window (checked by +axi_sw_mst_sync).
  //   slaves_ / masters_: locations with a live transactor, so an import for any other location returns at once.
  //   sync_hold_all(): messenger thread; every +axi_sw_sync slave stops handing read data to the callback thread, as
  //     it does inside its own import, until its next quiescent poll.
  //   sync_quiesce_all_: DPI thread; polls every +axi_sw_sync slave until it is quiescent (returns true on a timeout).
  //     Set by axi_sw.cpp.
  struct emu_hold_guard {
    emu_hold_guard() { emu_held_.fetch_add(1); }
    ~emu_hold_guard() { emu_held_.fetch_sub(1); }
    emu_hold_guard(const emu_hold_guard&) = delete;
    emu_hold_guard& operator=(const emu_hold_guard&) = delete;
  };
  static bool emu_held() { return emu_held_.load() > 0; }

  static void open_direct_window() { direct_window_ = true; }
  static void close_direct_window() { direct_window_ = false; }
  static bool direct_window_open() { return direct_window_ && emu_held(); }

  static void set_sync_window_ok() { sync_window_ok_ = true; }
  static bool sync_window_ok() { return sync_window_ok_; }

  enum class xtor_t { SLAVE,
                      MASTER };
  static void register_xtor(xtor_t t, cvm::topology::loc_t loc) {
    std::lock_guard<std::mutex> l(sync_slaves_mutex_);
    (t == xtor_t::SLAVE ? slaves_ : masters_).push_back(loc);
    if (t == xtor_t::SLAVE)
      slaves_seen_.push_back(loc);
  }
  // True if a slave was ever constructed at loc (it may be destroyed by now, e.g. at end of test).
  static bool slave_seen(cvm::topology::loc_t loc) {
    std::lock_guard<std::mutex> l(sync_slaves_mutex_);
    return std::find(slaves_seen_.begin(), slaves_seen_.end(), loc) != slaves_seen_.end();
  }
  static void unregister_xtor(xtor_t t, cvm::topology::loc_t loc) {
    std::lock_guard<std::mutex> l(sync_slaves_mutex_);
    std::erase(t == xtor_t::SLAVE ? slaves_ : masters_, loc);
  }
  static bool xtor_alive(xtor_t t, cvm::topology::loc_t loc) {
    std::lock_guard<std::mutex> l(sync_slaves_mutex_);
    const auto& v = t == xtor_t::SLAVE ? slaves_ : masters_;
    return std::find(v.begin(), v.end(), loc) != v.end();
  }

  static void register_sync_slave(cvm::topology::loc_t loc, std::function<void()> hold) {
    std::lock_guard<std::mutex> l(sync_slaves_mutex_);
    sync_slaves_.emplace_back(loc, std::move(hold));
  }
  static void unregister_sync_slave(cvm::topology::loc_t loc) {
    std::lock_guard<std::mutex> l(sync_slaves_mutex_);
    std::erase_if(sync_slaves_, [loc](const auto& e) { return e.first == loc; });
  }
  static std::vector<cvm::topology::loc_t> sync_slave_locs() {
    std::lock_guard<std::mutex> l(sync_slaves_mutex_);
    std::vector<cvm::topology::loc_t> v;
    for (const auto& e : sync_slaves_)
      v.push_back(e.first);
    return v;
  }
  static void sync_hold_all() {
    std::lock_guard<std::mutex> l(sync_slaves_mutex_);
    for (const auto& e : sync_slaves_)
      e.second();
  }
  static inline std::function<bool()> sync_quiesce_all_;

private:
  static inline std::atomic<int> emu_held_{0};
  static inline bool direct_window_ = false;
  static inline std::atomic<bool> sync_window_ok_{false};
  static inline std::vector<cvm::topology::loc_t> slaves_;
  static inline std::vector<cvm::topology::loc_t> masters_;
  static inline std::vector<cvm::topology::loc_t> slaves_seen_;
  static inline std::mutex sync_slaves_mutex_;
  static inline std::vector<std::pair<cvm::topology::loc_t, std::function<void()>>> sync_slaves_;

public:
  cvm::messenger::task<void> a(const a_t&);
  cvm::messenger::task<void> w(w_t&&);
  std::pair<bool, r_t> r(bool block = false);
  std::pair<bool, b_t> b();
  void reset();
};
