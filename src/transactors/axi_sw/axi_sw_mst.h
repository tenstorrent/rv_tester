// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

#pragma once
#include <algorithm>
#include <atomic>
#include <bitset>
#include <vector>
#include <variant>
#include <typeinfo>
#include "src/transactors/axi_sw/axi.h"

#include "cvm/topology.hpp"
#include "cvm/registry.hpp"
#include "cvm/plusargs.hpp"
#include "cvm/bitmanip.hpp"
#include "cvm/logger.hpp"
#include "cvm/random.hpp"
#include "rv_tester_transactions.hpp"

#include "axi_sw_mst_plusargs.h"
#include "axi_sw_mst_rpc.h"

namespace _axi_sw_mst {
extern "C" {
void axi_sw_mst_ar(uint32_t id, uint64_t addr, uint8_t len, uint8_t size, uint8_t burst, uint8_t lock, uint8_t cache, uint8_t prot, uint8_t qos, uint8_t region, uint8_t user);
void axi_sw_mst_aw(uint32_t id, uint64_t addr, uint8_t len, uint8_t size, uint8_t burst, uint8_t lock, uint8_t cache, uint8_t prot, uint8_t qos, uint8_t region, uint8_t atop, uint8_t user);
void axi_sw_mst_w_8(const uint8_t* data, const uint8_t* strb, uint8_t last);
void axi_sw_mst_w_64(const uint8_t* data, const uint8_t* strb, uint8_t last);
}
} // namespace _axi_sw_mst

struct axi_sw_mst_reset_t {};

// +axi_sw_mst_sync: synchronous transport for accesses the DUT makes in the axi_sw device window
// [+axi_sw_device_addr_lo, +axi_sw_device_addr_hi), which a sysmod device (mmr_txn_router) forwards back into the DUT
// through this master. Two host-timed steps become DUT-timed:
//   request:  the forwarded AR/AW/W is pushed to the RTL queue from the messenger thread while the import that
//             delivered the DUT's access (axi_sw_sync_req), or the previous response (axi_sw_mst_sync_rsp), still
//             holds the emulator, instead of being queued to the callback thread;
//   response: the RTL passes every B / R beat to the host through the blocking import axi_sw_mst_sync_rsp instead of
//             the streaming bs/rs messages; for a forwarded access the import returns only when every +axi_sw_sync
//             slave is quiescent again, i.e. the read data the response unblocks is in the slave's RTL read queue.
// Requests that do not forward a device-window access (accept clock 0) keep the callback-thread push, and their
// responses are delivered through the import without waiting for the slaves.
struct axi_sw_mst_sync_stats_t {
  std::atomic<std::uint64_t> rsp_calls{0};     // axi_sw_mst_sync_rsp imports
  std::atomic<std::uint64_t> rsp_forwarded{0}; // of those, for a forwarded access (slaves waited for)
  std::atomic<std::uint64_t> rsp_timeouts{0};  // of those, a slave still busy after +axi_sw_sync_wait_us
  std::atomic<std::int64_t> rsp_max_wait_ns{0};
  std::atomic<std::int64_t> rsp_sum_wait_ns{0};
  std::atomic<std::uint64_t> a_forwarded{0};   // AR/AW requests pushed that forward a device-window access
  std::atomic<std::uint64_t> a_other{0};       // other AR/AW requests pushed
  std::atomic<std::uint64_t> push_direct{0};   // RTL queue pushes made with the emulator held
  std::atomic<std::uint64_t> push_fallback{0}; // forwarded pushes that had to go through the callback thread
};

struct axi_sw_mst_sync_rsp_t {
  std::uint64_t clock;
  bool b_valid;
  std::uint32_t b_id;
  std::uint8_t b_resp;
  bool r_valid;
  std::uint32_t r_id;
  std::uint8_t r_resp;
  std::uint8_t r_last;
  std::bitset<512> r_data;
  bool* forwarded;
  std::atomic<bool>* done;
  axi_sw_mst_sync_stats_t** stats_out;
};

inline std::atomic<int> axi_sw_mst_alive{0};

template <typename B, typename R, typename ARQ, typename AWQ, typename WQ>
class axi_sw_mst {

public:
  struct lock_t {

  public:
    lock_t() = delete;
    lock_t(const lock_t&) = delete;
    lock_t& operator=(const lock_t&) = delete;
    lock_t(bool* ptr) : lock_(ptr) {};

    ~lock_t() {
      release();
    };

    constexpr explicit operator bool() const { return lock_ && *lock_; };

    void release() {
      if (lock_)
        *lock_ = false;
    }

  private:
    bool* lock_ = nullptr;
  };

private:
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

  inline void alloc_id(uint32_t id) {
    ids_[id] = false;
  }
  inline bool used_id(uint32_t id) {
    return !ids_[id];
  }

  inline void free_id(uint32_t id) {
    ids_[id] = true;
  }

  unsigned count_free_ids() {
    return static_cast<unsigned>(std::count(ids_.begin(), ids_.end(), true));
  }

  bool next_id(uint32_t& id, axi::seqid_t seqid) {
    std::vector<size_t> valid_indices;
    size_t ids_start = FLAGS_axi_disable_seqid_alloc ? 0 : (seqid << (id_width_ - seqid_width_));
    size_t ids_end = FLAGS_axi_disable_seqid_alloc ? ids_.size() : ids_start + ids_.size() / (1 << seqid_width_);
    for (size_t i = ids_start; i < ids_end; ++i) {
      if (ids_[i]) {
        valid_indices.push_back(i);
      }
    }

    if (valid_indices.empty()) {
      return false;
    }

    // Randomly select one of the valid indices
    size_t random_index;
    if (FLAGS_axi_rand_id_alloc) {
      uint32_t idx = (rng() % valid_indices.size()) & 0xffffff;
      random_index = valid_indices[idx];
    } else {
      random_index = valid_indices[0];
    }

    id = random_index;
    ids_[random_index] = false; // Mark as used
    return true;
  }

  // If an id is available, claim it and return the value.
  // Otherwise, indicate no ID's are available.
  std::optional<unsigned> claim_id() {
    unsigned id;
    if (next_id(id)) {
      return id;
    } else
      return std::nullopt;
  }

  lock_t try_lock() {
    bool locked = locked_;
    locked_ = true;
    return lock_t{locked ? nullptr : &locked_};
  }

  std::optional<unsigned> read(transactor::read_request_t r);

  std::string name_;
  cvm::topology::loc_t loc_;
  unsigned id_;
  size_t id_width_;
  size_t data_width_;
  size_t strb_width_;

  const size_t ar_q_max_, ar_q_ptr_max_;
  const size_t aw_q_max_, aw_q_ptr_max_;
  const size_t w_q_max_, w_q_ptr_max_;

  uint32_t ar_q_rptr_, ar_q_wptr_;
  uint32_t aw_q_rptr_, aw_q_wptr_;
  uint32_t w_q_rptr_, w_q_wptr_;

  // when wptr wraps to 0, 0 - rptr_ could underflow so add ptr_max_
  static bool q_full(uint32_t wptr, uint32_t rptr, size_t q_max, size_t ptr_max) {
    return ((wptr + ptr_max - rptr) % ptr_max) >= q_max;
  }

  std::vector<bool> ids_;
  std::vector<bool> exp_err_rsp_ids_;
  std::vector<bool> allow_decerr_resp_ids_;
  std::vector<bool> allow_slverr_resp_ids_;
  std::vector<size_t> sizes_;
  std::unordered_map<size_t, std::vector<uint8_t>> read_data_;
  std::vector<std::variant<axi::a_t, axi::w_t>> transactions_;

  uint64_t read_bytes_;
  uint64_t write_bytes_;

  cvm::rand::uniform_dist<uint32_t> rng;
  bool locked_ = false;

  // ---- +axi_sw_mst_sync ----
  std::vector<bool> fwd_ids_;                   // id carries a request that forwards a device-window access
  bool w_direct_ = false;                       // the W beats being pushed belong to an AW pushed with the emulator held
  std::atomic<std::uint64_t> async_pending_{0}; // callback-thread pushes queued and not yet executed
  bool sync_cfg_checked_ = false;
  axi_sw_mst_sync_stats_t sync_stats_;

  // A forwarded request may be pushed straight to the RTL only inside an import's direct window (the emulator is
  // held and the import has not made its last poll) and while no earlier push is still waiting on the callback
  // thread (it would be overtaken in the RTL queue).
  bool direct_ok(bool forwarded) {
    if (!FLAGS_axi_sw_mst_sync || !forwarded)
      return false;
    if (axi::direct_window_open() && async_pending_.load() == 0)
      return true;
    sync_stats_.push_fallback.fetch_add(1);
    return false;
  }

  template <typename F>
  void emit(bool direct, F&& f) {
    if (direct) {
      sync_stats_.push_direct.fetch_add(1);
      cvm::registry::callbacks.call(loc_, std::function<void()>(std::forward<F>(f)));
    } else {
      async_pending_.fetch_add(1);
      cvm::registry::callbacks.push(
          loc_,
          std::function<void()>([this, g = std::function<void()>(std::forward<F>(f))]() {
            g();
            async_pending_.fetch_sub(1);
          }));
    }
  }

  template <typename D>
  static void sync_set_bits(D& d, const std::bitset<512>& s) {
    if constexpr (std::is_integral_v<D>) {
      d = static_cast<D>((s & std::bitset<512>(~0ull)).to_ullong());
    } else {
      for (std::size_t i = 0; i < d.size() && i < s.size(); ++i)
        d[i] = s[i];
    }
  }

  // The B and/or R beat of one clock (messenger thread; the DPI thread waits on m.done with the emulator stopped).
  // For a forwarded access the slaves are put on hold first, so the read data this response unblocks is pushed by
  // the quiescence polls that follow, not by the callback thread.
  // This relies on messenger.signal being immediate: process(b)/process(r) resume the device coroutine that waits for
  // the response inside this handler, so it has run (and pushed its next forwarded request) before the first poll.
  void sync_rsp(const axi_sw_mst_sync_rsp_t& m) {
    struct _t {
      std::atomic<bool>& d;
      _t(std::atomic<bool>& d) : d(d) {}
      ~_t() {
        d = true;
        d.notify_one();
      }
    } _(*m.done);

    *m.stats_out = &sync_stats_;
    bool fwd = false;
    if (m.b_valid && m.b_id < fwd_ids_.size())
      fwd = fwd || fwd_ids_[m.b_id];
    if (m.r_valid && m.r_last && m.r_id < fwd_ids_.size())
      fwd = fwd || fwd_ids_[m.r_id];
    if (!sync_cfg_checked_) {
      sync_cfg_checked_ = true;
      if (!axi::sync_window_ok())
        cvm::log(cvm::ERROR, "[{}] +axi_sw_mst_sync needs +axi_sw_sync and +axi_sw_device_addr_lo/hi on an axi_sw slave\n", name_);
    }
    // Polls follow only for a forwarded access with a +axi_sw_sync slave to poll; the last one closes the window.
    fwd = fwd && bool(axi::sync_quiesce_all_) && !axi::sync_slave_locs().empty();
    axi::open_direct_window();
    struct _w {
      bool close;
      ~_w() {
        if (close)
          axi::close_direct_window();
      }
    } _w_{!fwd};
    if (fwd)
      axi::sync_hold_all();
    *m.forwarded = fwd;
    if (m.b_valid) {
      B b{};
      b.id = static_cast<decltype(b.id)>(m.b_id);
      b.resp = static_cast<decltype(b.resp)>(m.b_resp);
      if (m.b_id < fwd_ids_.size())
        fwd_ids_[m.b_id] = false;
      process(b);
    }
    if (m.r_valid) {
      R r{};
      r.id = static_cast<decltype(r.id)>(m.r_id);
      r.resp = static_cast<decltype(r.resp)>(m.r_resp);
      r.last = static_cast<decltype(r.last)>(m.r_last);
      sync_set_bits(r.data, m.r_data);
      if (m.r_last && m.r_id < fwd_ids_.size())
        fwd_ids_[m.r_id] = false;
      process(r);
    }
  }

  static constexpr std::uint64_t kOtherLogMax = 50;
  void note_request(const axi::a_t& a) {
    if (a.id < fwd_ids_.size())
      fwd_ids_[a.id] = a.accept_clock != 0;
    if (a.accept_clock != 0) {
      sync_stats_.a_forwarded.fetch_add(1);
    } else {
      const std::uint64_t n = sync_stats_.a_other.fetch_add(1) + 1;
      if (FLAGS_axi_sw_mst_sync && n <= kOtherLogMax)
        cvm::log(cvm::NONE, "[axi_sw_mst_other] {}{} {} addr={:#x} id={} (not a forwarded device-window access)\n",
                 name_, id_, a.w ? "aw" : "ar", a.addr, a.id);
    }
  }

public:
  axi_sw_mst(cvm::topology::loc_t loc, unsigned id)
      : loc_(loc), id_(id),
        id_width_(cvm::topology::attr(loc_, "ID_WIDTH").second),
        data_width_(cvm::topology::attr(loc_, "DATA_WIDTH").second),
        strb_width_(cvm::topology::attr(loc_, "STRB_WIDTH").second),
        ar_q_max_(cvm::topology::attr(loc_, "AR_Q_MAX").second),
        ar_q_ptr_max_(cvm::topology::attr(loc_, "AR_Q_PTR_MAX").second),
        aw_q_max_(cvm::topology::attr(loc_, "AW_Q_MAX").second),
        aw_q_ptr_max_(cvm::topology::attr(loc_, "AW_Q_PTR_MAX").second),
        w_q_max_(cvm::topology::attr(loc_, "W_Q_MAX").second),
        w_q_ptr_max_(cvm::topology::attr(loc_, "W_Q_PTR_MAX").second),
        ar_q_rptr_(0), ar_q_wptr_(ar_q_max_),
        aw_q_rptr_(0), aw_q_wptr_(aw_q_max_),
        w_q_rptr_(0), w_q_wptr_(w_q_max_),
        ids_(size_t(1) << id_width_, true),
        exp_err_rsp_ids_(size_t(1) << id_width_, false),
        allow_decerr_resp_ids_(size_t(1) << id_width_, false),
        allow_slverr_resp_ids_(size_t(1) << id_width_, false),
        read_bytes_(0), write_bytes_(0) {
    name_ = cvm::topology::name(loc_);
    std::transform(name_.begin(), name_.end(), name_.begin(), [](unsigned char c) { return std::tolower(c); });

    // available burst sizes
    uint32_t max_size = data_width_ >> 3;
    for (uint32_t i = 1; i <= max_size; i *= 2)
      sizes_.push_back(i);

    cvm::registry::messenger.connect<axi_sw_mst_reset_t>(
        loc_,
        [this](const auto&) { return this->reset_ptrs(); });

    connect<B, R, ARQ, AWQ, WQ>();

    fwd_ids_.assign(size_t(1) << id_width_, false);
    cvm::registry::messenger.connect<axi_sw_mst_sync_rsp_t>(
        loc_,
        [this](const axi_sw_mst_sync_rsp_t& v) { this->sync_rsp(v); });
    axi_sw_mst_alive.fetch_add(1);
    axi::register_xtor(axi::xtor_t::MASTER, loc_);

    connect<
        axi::a_t,
        axi::w_t>();

    connect<
        transactor::read_request_t,
        transactor::write_request_t>();

    cvm::registry::messenger.procedure<push_ar_no_id_rpc>(loc, [this](const axi::a_no_id_t& ar, axi::id_t& id) { return this->push_a_no_id(false, ar, id); });
    cvm::registry::messenger.procedure<axi_sw_mst_push_ar_no_id_rpc>(loc, [this](const axi::a_no_id_t& ar, axi::id_t& id) { return this->push_a_no_id(false, ar, id); });
    cvm::registry::messenger.procedure<push_aw_no_id_rpc>(loc, [this](const axi::a_no_id_t& aw, axi::id_t& id) { return this->push_a_no_id(true, aw, id); });
    cvm::registry::messenger.procedure<axi_sw_mst_push_write_request_rpc>(loc, [this](const transactor::write_request_t& req, axi::id_t& id) { return this->push_write_request(req, id); });
    cvm::registry::messenger.procedure<push_w_rpc>(loc, [this](const axi::w_t& w) { return this->push_w(w); });
    cvm::registry::messenger.procedure<try_lock_rpc>(loc, [this]() { return this->try_lock(); });
    cvm::registry::messenger.procedure<free_aw_ids_rpc>(loc, [this]() { return this->count_free_ids(); });
    cvm::registry::messenger.procedure<axi_sw_mst_free_aw_ids_rpc>(loc, [this]() { return this->count_free_ids(); });
  }

  ~axi_sw_mst() {
    axi::unregister_xtor(axi::xtor_t::MASTER, loc_);
    axi_sw_mst_alive.fetch_sub(1);
    if (FLAGS_axi_sw_mst_sync) {
      const auto& s = sync_stats_;
      const uint64_t c = s.rsp_forwarded.load();
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}{}_sync_rsp_calls\": {}}}\n", name_, id_, s.rsp_calls.load());
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}{}_sync_rsp_forwarded\": {}}}\n", name_, id_, c);
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}{}_sync_rsp_timeouts\": {}}}\n", name_, id_, s.rsp_timeouts.load());
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}{}_sync_rsp_mean_wait_us\": {:.1f}}}\n", name_, id_,
               c ? s.rsp_sum_wait_ns.load() / 1e3 / c : 0.0);
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}{}_sync_rsp_max_wait_us\": {:.1f}}}\n", name_, id_, s.rsp_max_wait_ns.load() / 1e3);
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}{}_sync_a_forwarded\": {}}}\n", name_, id_, s.a_forwarded.load());
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}{}_sync_a_other\": {}}}\n", name_, id_, s.a_other.load());
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}{}_sync_push_direct\": {}}}\n", name_, id_, s.push_direct.load());
      cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}{}_sync_push_fallback\": {}}}\n", name_, id_, s.push_fallback.load());
    }
    cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}{}_read_bytes\": {}}}\n", name_, id_, read_bytes_);
    cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}{}_write_bytes\": {}}}\n", name_, id_, write_bytes_);
  }

  void process(const B& b) {
    if (used_id(b.id) && ((exp_err_rsp_ids_[b.id] && b.resp == axi::RESP_OKAY) || (!exp_err_rsp_ids_[b.id] && b.resp != axi::RESP_OKAY))) {
      if (!((FLAGS_axi_allow_decerr_resp || allow_decerr_resp_ids_[b.id]) && b.resp == axi::RESP_DECERR) && !((FLAGS_axi_allow_slverr_resp || allow_slverr_resp_ids_[b.id]) && b.resp == axi::RESP_SLVERR)) {
        cvm::log(cvm::ERROR, "[{}] bad b.response id: {} Expected: {} Actual: {} \n", name_, b.id, exp_err_rsp_ids_[b.id] ? uint8_t(axi::RESP_DECERR) : uint8_t(axi::RESP_OKAY), uint8_t(b.resp));
        return;
      } else {
        cvm::log(cvm::HIGH, "[{}] Allowing error b.response id: {} resp: {}\n", name_, b.id, b.resp);
      }
    }

    cvm::log(cvm::FULL, "[axi_sw_mst]  b.response id: {} resp: {}\n", b.id, b.resp);

    cvm::registry::messenger.signal<axi::b_t>(
        loc_,
        axi::b_t(b.id, axi::resp_t(b.resp)));

    cvm::registry::messenger.signal<transactor::write_response_t>(
        loc_,
        transactor::write_response_t{b.id, b.resp});

    free_id(b.id);
    push_transactions();
  }

  void process(const R& r) {
    if (used_id(r.id) && ((exp_err_rsp_ids_[r.id] && r.resp == axi::RESP_OKAY) || (!exp_err_rsp_ids_[r.id] && r.resp != axi::RESP_OKAY))) {
      if (!((FLAGS_axi_allow_decerr_resp || allow_decerr_resp_ids_[r.id]) && r.resp == axi::RESP_DECERR) && !((FLAGS_axi_allow_slverr_resp || allow_slverr_resp_ids_[r.id]) && r.resp == axi::RESP_SLVERR)) {
        cvm::log(cvm::ERROR, "[{}] bad r.response id: {} Expected: {} Actual: {} \n", name_, r.id, exp_err_rsp_ids_[r.id] ? uint8_t(axi::RESP_DECERR) : uint8_t(axi::RESP_OKAY), uint8_t(r.resp));
        return;
      } else {
        cvm::log(cvm::HIGH, "[{}] Allowing error r.response id: {} resp: {} last: {}\n", name_, r.id, r.resp, r.last);
      }
    }

    cvm::log(cvm::FULL, "[axi_sw_mst]  r.response id: {} resp: {} last: {}\n", r.id, r.resp, r.last);

    axi::data_t vdata = cvm::bitmanip::slice<decltype(r.data), axi::data_t>(r.data);
    std::string d;
    for (int i = int(data_width_ / 8) - 1; i >= 0; i--)
      d += fmt::format("{:02x}", vdata[i]);
    cvm::log(cvm::FULL, "[axi_sw_mst] axi_sw_r_{}: id={}, last={}, data={}\n", data_width_ / 8, r.id, r.last, d);

    cvm::registry::messenger.signal<axi::r_t>(
        loc_,
        axi::r_t(r.id, axi::resp_t(r.resp), vdata, r.last));

    cvm::log(cvm::FULL, "[axi_sw_mst]  Copy Data to read_data_t id: {} resp: {} last: {}\n", r.id, r.resp, r.last);
    read_data_[r.id].insert(read_data_[r.id].end(), vdata.begin(), vdata.end());

    if (r.last) {
      cvm::registry::messenger.signal<transactor::read_response_t>(
          loc_,
          transactor::read_response_t{r.id, std::move(read_data_[r.id]), r.resp});

      free_id(r.id);
      read_data_[r.id] = {};
    }
    cvm::log(cvm::FULL, "[axi_sw_mst]  Free id {} and call PUSH_transactions \n", r.id);
    push_transactions();
  }

  void process(const ARQ& ar_q_ptr) {
    ar_q_rptr_ = ar_q_ptr.ar_ptr;
    push_transactions();
  }

  void process(const AWQ& aw_q_ptr) {
    aw_q_rptr_ = aw_q_ptr.aw_ptr;
    push_transactions();
  }

  void process(const WQ& w_q_ptr) {
    w_q_rptr_ = w_q_ptr.w_ptr;
    push_transactions();
  }

  void process(const axi::a_t& a) {
    //id check
    if (used_id(a.id)) {
      cvm::log(cvm::ERROR, "[{}] bad request id: {}, pass unused id for transaction \n", name_, a.id);
      return;
    }
    alloc_id(a.id);
    exp_err_rsp_ids_[a.id] = a.exp_err_rsp;
    allow_decerr_resp_ids_[a.id] = a.allow_decerr_resp;
    allow_slverr_resp_ids_[a.id] = a.allow_slverr_resp;

    note_request(a);
    transactions_.emplace_back(a);
    push_transactions();
  }

  void process(const axi::w_t& w) {
    transactions_.emplace_back(w);
    push_transactions();
  }

  bool a_wrapper(uint64_t req_addr, size_t req_length, axi::a_t& a, bool alloc_id = true) {

    a.addr = req_addr;
    a.burst = axi::BURST_INCR;
    a.atop = false;
    a.lock = false;

    if (alloc_id && !next_id(a.id, a.seqid)) {
      cvm::log(cvm::NONE, "[{}] No free id's remaining for axi master\n", name_);
      return false;
    }

    if ((a.addr & axi::addr_t(~0xFFF)) != ((a.addr + req_length - 1) & axi::addr_t(~0xFFF))) {
      cvm::log(cvm::ERROR, "[{}] Request crosses 4k boundary, addr: {}, length: {}\n", name_, req_addr, req_length);
      return false;
    }

    // this can be optimized but for now, assume if doesn't fit in single burst.len == 1, then
    // use byte stream
    auto it = std::find(sizes_.begin(), sizes_.end(), req_length);
    a.len = (it != sizes_.end()) ? 0 : req_length - 1;
    a.size = (it != sizes_.end()) ? __builtin_ctz(req_length) : 0;

    return true;
  }

  bool push_a_no_id(const bool& aw, const axi::a_no_id_t& a_no_id, axi::id_t& id) {
    axi::a_t a{a_no_id};
    a.w = aw;

    if (a_no_id.is_manual_id) {
      id = a_no_id.manual_id;
    } else {
      if (!next_id(id, a.seqid)) {
        cvm::log(cvm::NONE, "[{}] No free id's remaining for axi master\n", name_);
        return false;
      }
    }
    a.id = id;
    exp_err_rsp_ids_[a.id] = a.exp_err_rsp;
    allow_decerr_resp_ids_[a.id] = a.allow_decerr_resp;
    allow_slverr_resp_ids_[a.id] = a.allow_slverr_resp;

    note_request(a);
    transactions_.emplace_back(a);
    push_transactions();
    return true;
  }

  void push_w(const axi::w_t& w) {
    transactions_.emplace_back(w);
    push_transactions();
  }

  void push_transactions() {

    cvm::log(cvm::FULL, "Calling Push transactions\n");

    auto push = [this](auto&& arg) -> bool {
      using T = std::decay_t<decltype(arg)>;

      if constexpr (std::is_same_v<T, axi::a_t>) {
        bool write = arg.w;

        if (!write) {
          read_bytes_ = read_bytes_ + (1ull << arg.size);
          cvm::log(cvm::FULL, "[axi_sw_mst] ar: [id={}, addr={:#x},len={} size={} burst={} lock={}]\n", arg.id, arg.addr, arg.len, arg.size, arg.burst, arg.lock);
          cvm::log(cvm::FULL, "[axi_sw_mst] ar: [ar_q_wptr:{} ar_q_rptr:{} ar_q_max_:{}]\n", ar_q_wptr_, ar_q_rptr_, ar_q_max_);
          if (!q_full(ar_q_wptr_, ar_q_rptr_, ar_q_max_, ar_q_ptr_max_)) {
            ar_q_wptr_ = (ar_q_wptr_ + 1) % ar_q_ptr_max_;
            emit(direct_ok(arg.accept_clock != 0),
                 [=]() { _axi_sw_mst::axi_sw_mst_ar(arg.id, arg.addr, arg.len, arg.size, arg.burst, arg.lock, arg.cache, arg.prot, arg.qos, arg.region, arg.user); });
          } else {
            cvm::log(cvm::FULL, "[axi_sw_mst] skipping ar_req\n");
            return false;
          }
        } else {
          write_bytes_ = write_bytes_ + (1ull << arg.size);
          cvm::log(cvm::FULL, "[axi_sw_mst] aw: [id={}, addr={:#x}, len={}, size={}, burst={}, lock={}]\n", arg.id, arg.addr, arg.len, arg.size, arg.burst, arg.lock);
          cvm::log(cvm::FULL, "[axi_sw_mst] aw: [aw_q_wptr:{} aw_q_rptr:{} aw_q_max_:{}]\n", aw_q_wptr_, aw_q_rptr_, aw_q_max_);
          if (!q_full(aw_q_wptr_, aw_q_rptr_, aw_q_max_, aw_q_ptr_max_)) {
            aw_q_wptr_ = (aw_q_wptr_ + 1) % aw_q_ptr_max_;
            w_direct_ = direct_ok(arg.accept_clock != 0); // its W beats follow it the same way
            emit(w_direct_,
                 [=]() { _axi_sw_mst::axi_sw_mst_aw(arg.id, arg.addr, arg.len, arg.size, arg.burst, arg.lock, arg.cache, arg.prot, arg.qos, arg.region, arg.atop.transaction, arg.user); });
          } else {
            cvm::log(cvm::FULL, "[axi_sw_mst] skipping aw_req\n");
            return false;
          }
        }
      } else if constexpr (std::is_same_v<T, axi::w_t>) {
        cvm::log(cvm::FULL, "[axi_sw_mst] wdata w_q_wptr:{} w_q_rptr:{} w_q_max_:{} \n", w_q_wptr_, w_q_rptr_, w_q_max_);
        if (!q_full(w_q_wptr_, w_q_rptr_, w_q_max_, w_q_ptr_max_)) {
          w_q_wptr_ = (w_q_wptr_ + 1) % w_q_ptr_max_;

          if (arg.strb.size() == 0) {
            cvm::log(cvm::ERROR, "[{}] strb size is 0\n", name_);
            return false;
          }

          if (arg.strb.size() != arg.data.size()) {
            cvm::log(cvm::ERROR, "[{}] strb size != data size\n", name_);
            return false;
          }

          emit(w_direct_ && direct_ok(true),
               [=, this]() {
                 std::vector<uint8_t> strb(((arg.strb.size() - 1) >> 3) + 1, 0);
                 for (size_t i = 0; i < arg.strb.size(); i++) {
                   size_t idx = i >> 3;
                   strb[idx] |= arg.strb[i] << i % 8;
                 }
                 std::string d;
                 for (int i = 0; i < int(data_width_ / 8); i++)
                   d += fmt::format("{:02x}", arg.data[i]);
                 cvm::log(cvm::FULL, "[axi_sw_mst] axi_sw_w_{}: data={}\n", data_width_ / 8, d);
                 if (data_width_ == 64)
                   _axi_sw_mst::axi_sw_mst_w_8(arg.data.data(), strb.data(), arg.last);
                 else if (data_width_ == 512)
                   _axi_sw_mst::axi_sw_mst_w_64(arg.data.data(), strb.data(), arg.last);
                 else
                   cvm::log(cvm::ERROR, "[{}] unsupported data width {}\n", name_, data_width_);
               });
        } else {
          cvm::log(cvm::FULL, "[axi_sw_mst] skipping wdata\n");
          return false;
        }
      } else {
        cvm::log(cvm::ERROR, "[axi_sw_mst] unhandled axi_mst transaction type\n");
        return false;
      }
      return true;
    };

    auto head = transactions_.begin();
    while (head != transactions_.end()) {
      int r = std::visit(push, *head);
      cvm::log(cvm::FULL, "[axi_sw_mst] visit returned {}\n", r);
      if (!r) {
        if (!FLAGS_axi_sw_mst_greedy_queue)
          break;
        else {
          head++;
          continue;
        }
      }
      head = transactions_.erase(head);
    }

    cvm::log(cvm::FULL, "[axi_sw_mst] transactions left {}\n", transactions_.size());
  }

  // Manual ids bypass the allocator (as push_a_no_id does); callers own their
  // uniqueness. Attributes are applied after a_wrapper so its defaults never
  // overwrite them.
  static void apply_attr(const transactor::axi_attr_t& attr, axi::a_t& a) {
    a.cache = axi::cache_mem_attr_t(attr.cache);
    a.prot = attr.prot;
    a.qos = attr.qos;
    a.region = attr.region;
    a.user = attr.user;
  }

  void process(const transactor::read_request_t& req) {
    axi::a_t a;
    a.w = false;
    a.exp_err_rsp = req.exp_err_rsp;
    if (req.attr.is_manual_id)
      a.id = req.attr.manual_id;

    if (!a_wrapper(req.addr, req.length, a, !req.attr.is_manual_id))
      return;
    apply_attr(req.attr, a);
    exp_err_rsp_ids_[a.id] = a.exp_err_rsp;
    allow_decerr_resp_ids_[a.id] = a.allow_decerr_resp;
    allow_slverr_resp_ids_[a.id] = a.allow_slverr_resp;
    note_request(a);
    transactions_.emplace_back(a);
    push_transactions();
  }

  void process(const transactor::write_request_t& req) {
    axi::id_t id;
    push_write_request(req, id);
  }

  // Push a rerouted write and return the allocated AXI id so the caller can
  // correlate the B-response (write_response_t) and recover its resp code.
  bool push_write_request(const transactor::write_request_t& req, axi::id_t& id) {
    axi::a_t a;
    a.w = true;
    a.exp_err_rsp = req.exp_err_rsp;
    a.allow_decerr_resp = req.allow_decerr_resp;
    if (req.attr.is_manual_id)
      a.id = req.attr.manual_id;

    if (!a_wrapper(req.addr, req.length, a, !req.attr.is_manual_id))
      return false;
    apply_attr(req.attr, a);
    // Fault-sim: force a wider AxSIZE than the payload to exercise the size lane;
    // a.len stays single-beat so only the payload bytes are strobed.
    if (req.size_override)
      a.size = req.size_override;
    a.accept_clock = req.accept_clock;
    id = a.id;
    exp_err_rsp_ids_[a.id] = a.exp_err_rsp;
    allow_decerr_resp_ids_[a.id] = a.allow_decerr_resp;
    allow_slverr_resp_ids_[a.id] = a.allow_slverr_resp;
    note_request(a);
    transactions_.emplace_back(a);

    size_t pow2size = size_t(1) << a.size;
    size_t bus_bytes = data_width_ >> 3;
    for (int32_t i = a.len; i >= 0; i--) {
      // Build a full-bus-width beat: the DPI push (axi_sw_mst_w_*) always
      // consumes a complete beat's worth of data/strobe, and AXI requires
      // narrow-transfer bytes on the lanes addressed by AWADDR (addr % bus
      // width), not packed at the LSB. req.data/req.strb carry the payload
      // LSB-packed (byte 0 = byte at req.addr).
      axi::data_t data(bus_bytes, 0);
      axi::strb_t strb(strb_width_, false);

      size_t beat = size_t(a.len) - size_t(i);
      size_t src = pow2size * beat;
      size_t lane = (req.addr + src) % bus_bytes;
      for (size_t b = 0; b < pow2size && (src + b) < req.data.size(); b++) {
        data[lane + b] = req.data[src + b];
        strb[lane + b] = req.strb[src + b];
      }
      transactions_.emplace_back(axi::w_t{std::move(data), std::move(strb), i == 0});
    }
    push_transactions();
    return true;
  }

  void reset_ptrs() {

    cvm::log(cvm::HIGH, "[axi_sw_mst] reset_ptrs loc={}\n", loc_);
    ar_q_wptr_ = 0;
    aw_q_wptr_ = 0;
    w_q_wptr_ = 0;
  }
  CVM_MESSENGER_procedure_call(push_ar_no_id_rpc, bool(const axi::a_no_id_t& ar, axi::id_t& id));
  CVM_MESSENGER_procedure_call(push_aw_no_id_rpc, bool(const axi::a_no_id_t& aw, axi::id_t& id));
  CVM_MESSENGER_procedure_call(push_w_rpc, void(const axi::w_t& w));
  CVM_MESSENGER_procedure_call(try_lock_rpc, lock_t());
  CVM_MESSENGER_procedure_call(free_aw_ids_rpc, unsigned());
};
