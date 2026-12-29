// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

#include <thread>
#include <cassert>
#include <algorithm>
#include <vector>
#include <string>
#include <sstream>
#include <regex>
#include <filesystem>
#include "src/transactors/axi_sw/axi.h"
#include "src/transactors/axi_sw/eam.hpp"
#include "src/rv_tester_plusargs.h"
#include "cvm/logger.hpp"
#include "cvm/random.hpp"

// Error responses
DEFINE_string(axi_resp_slverr_addr, "", "List of addresses that need slverr response, can be a single value or a range. Ex: 0x1000,0x2000-0x3000");
DEFINE_string(axi_resp_decerr_addr, "", "List of addresses that need decerr response, can be a single value or a range. Ex: 0x1000,0x2000-0x3000");
DEFINE_string(axi_resp_hang_addr, "", "List of addresses that give no response causing core hang, can be a single value or a range. Ex: 0x1000,0x2000-0x3000");
DEFINE_int32(axi_resp_slverr_threshold, 2, "Threshold upto which  slverr injection happens for a particular address");
DEFINE_int32(axi_resp_decerr_threshold, 2, "Threshold upto which decerr injection happens for a particular address");
DEFINE_string(axi_resp_slverr_pattern, "", "Pattern for alternating slverr responses in format 'n:e' where n is normal responses and e is error responses");
DEFINE_string(axi_resp_decerr_pattern, "", "Pattern for alternating decerr responses in format 'n:e' where n is normal responses and e is error responses");
DEFINE_string(axi_resp_err_beat, "last", "Beats of a read burst that carry an injected slverr/decerr. last: last beat only. first: first beat only. all: every beat, decided on the first beat's address. addr: each beat whose own address is in the error list. random: last, first or all, chosen per cacheline from the simulation seed");
DEFINE_bool(axi_err_after_test_start, false, "Keep axi errors disabled till test_start_label");

template <typename T>
void atop_arithmetic(const axi::data_t& read_data, axi::data_t& write_data, const axi::atop_operation operation, const axi::len_t& len) {

  T read = 0, write = 0;
  for (axi::len_t i = 0; i < len; i++) {
    read |= T(read_data[i]) << (8 * i);
    write |= T(write_data[i]) << (8 * i);
  }

  T result;

  if (operation == axi::ATOP_SMAX || operation == axi::ATOP_UMAX)
    result = std::max(read, write);
  else if (operation == axi::ATOP_SMIN || operation == axi::ATOP_UMIN)
    result = std::min(read, write);
  else if (operation == axi::ATOP_ADD)
    result = read + write;
  else {
    assert(false && "unknown operation");
    result = write;
  }

  for (axi::len_t i = 0; i < len; i++) {
    write_data[i] = (result >> (8 * i)) & 0xff;
  }
}

axi::axi(const data_width_t& data_width, const cvm::topology::loc_t loc, const std::string& tag)
    : transactor(loc, tag), tag_(tag), data_width_(data_width) {
  cvm::log(cvm::MEDIUM, "[axi] Constructing axi for loc={} id={}\n", loc, tag);

  // RPC to allow external components to configure responses
  cvm::registry::messenger.procedure<configure_error_rpc>(loc, [this]() { return this->configure_error(); });
  cvm::registry::messenger.procedure<enable_error_rpc>(loc, [this]() { return this->enable_error(); });
  cvm::registry::messenger.procedure<disable_error_rpc>(loc, [this]() { return this->disable_error(); });
  cvm::registry::messenger.procedure<check_error_rpc>(loc, [this](addr_t addr, size_t& count) { return this->check_error(addr, count); });

  if (!std::filesystem::exists("bypass_axi_hang.txt")) {
    hang_list_.parse(FLAGS_axi_resp_hang_addr);
  }
  setup_error_lists();

  // Enable when test start label is observed
  if (FLAGS_axi_err_after_test_start) {
    disable_error();
  }
}

void axi::setup_error_lists() {
  cvm::log(cvm::MEDIUM, "[axi] configure error resp: slverr={}\n", FLAGS_axi_resp_slverr_addr);
  cvm::log(cvm::MEDIUM, "[axi] configure error resp: decerr={}\n", FLAGS_axi_resp_decerr_addr);

  slverr_list_.parse(FLAGS_axi_resp_slverr_addr);
  decerr_list_.parse(FLAGS_axi_resp_decerr_addr);

  // Set thresholds
  slverr_list_.set_threshold(READ, FLAGS_axi_resp_slverr_threshold);
  slverr_list_.set_threshold(WRITE, FLAGS_axi_resp_slverr_threshold);
  decerr_list_.set_threshold(READ, FLAGS_axi_resp_decerr_threshold);
  decerr_list_.set_threshold(WRITE, FLAGS_axi_resp_decerr_threshold);

  // Set patterns for slverr and decerr
  slverr_list_.set_pattern(READ, FLAGS_axi_resp_slverr_pattern);
  slverr_list_.set_pattern(WRITE, FLAGS_axi_resp_slverr_pattern);
  decerr_list_.set_pattern(READ, FLAGS_axi_resp_decerr_pattern);
  decerr_list_.set_pattern(WRITE, FLAGS_axi_resp_decerr_pattern);

  if (FLAGS_axi_resp_err_beat == "last") {
    err_beat_ = err_beat_t::LAST;
  } else if (FLAGS_axi_resp_err_beat == "first") {
    err_beat_ = err_beat_t::FIRST;
  } else if (FLAGS_axi_resp_err_beat == "all") {
    err_beat_ = err_beat_t::ALL;
  } else if (FLAGS_axi_resp_err_beat == "addr") {
    err_beat_ = err_beat_t::ADDR;
  } else if (FLAGS_axi_resp_err_beat == "random") {
    err_beat_ = err_beat_t::RANDOM;
  } else {
    cvm::log(cvm::ERROR, "[axi] unknown axi_resp_err_beat={}, expected last, first, all, addr or random\n", FLAGS_axi_resp_err_beat);
  }
}

axi::resp_t axi::read_error_resp(addr_t addr, read_error_ranges& hit) {
  if (!error_en_)
    return RESP_OKAY;

  auto note_range = [](std::vector<addr_t>& ranges, std::optional<uint64_t> start) {
    if (start && std::find(ranges.begin(), ranges.end(), *start) == ranges.end())
      ranges.push_back(*start);
  };
  note_range(hit.slverr, slverr_list_.range_start(addr));
  note_range(hit.decerr, decerr_list_.range_start(addr));

  resp_t resp = RESP_OKAY;
  if (slverr_list_.check_inject_error(addr, READ)) {
    resp = RESP_SLVERR;
    num_slverr_resp_++;
  }
  if (decerr_list_.check_inject_error(addr, READ)) {
    resp = RESP_DECERR;
    num_decerr_resp_++;
  }
  return resp;
}

void axi::advance_read_error_counts(const read_error_ranges& hit) {
  for (addr_t start : hit.slverr)
    slverr_list_.incr_count(start, READ);
  for (addr_t start : hit.decerr)
    decerr_list_.incr_count(start, READ);
}

void axi::configure_error() {
  // Clear existing ranges before parsing new ones to avoid accumulation
  slverr_list_ = bus_error_list<NUM_ACCESS_TYPES>();
  decerr_list_ = bus_error_list<NUM_ACCESS_TYPES>();

  setup_error_lists();
}

void axi::enable_error() {
  error_en_ = true;
  cvm::log(cvm::HIGH, "[axi] enable error resp for {}\n", tag_);
}

void axi::disable_error() {
  error_en_ = false;
  cvm::log(cvm::HIGH, "[axi] disable error resp for {}\n", tag_);
}

bool axi::check_error(addr_t addr, size_t& count) {
  addr &= ~FLAGS_pa_mask;
  bool has_slverr = slverr_list_.check_inject_error(addr, READ);
  bool has_decerr = decerr_list_.check_inject_error(addr, READ);

  // Get counts for both error types
  auto slverr_count = slverr_list_.get_count(addr, READ);
  auto decerr_count = decerr_list_.get_count(addr, READ);

  // Check if counts are non-zero
  bool slverr_count_nonzero = slverr_count.has_value() && slverr_count.value().get() > 0;
  bool decerr_count_nonzero = decerr_count.has_value() && decerr_count.value().get() > 0;

  size_t slverr_count_val = slverr_count.has_value() ? slverr_count.value().get() : 0;
  size_t decerr_count_val = decerr_count.has_value() ? decerr_count.value().get() : 0;

  // Set count based on priority: slverr first, then decerr, else 0
  count = (slverr_count_nonzero) ? slverr_count_val : (decerr_count_nonzero) ? decerr_count_val
                                                                             : 0;

  cvm::log(cvm::HIGH, "[axi] check_error for addr={:#x}: slverr={}, decerr={}, slverr_count={}, decerr_count={}, returned_count={}\n",
           addr, has_slverr, has_decerr, slverr_count_val, decerr_count_val, count);

  bool has_error = error_en_ && ((has_slverr && slverr_count_nonzero) || (has_decerr && decerr_count_nonzero));

  return has_error;
}

axi::~axi() {
  cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}_resp_slverr_count\": \"{}\"}}\n", tag_, num_slverr_resp_);
  cvm::log(cvm::NONE, "INFO_PASS_METRIC:{{\"{}_resp_decerr_count\": \"{}\"}}\n", tag_, num_decerr_resp_);
}

void axi::atop_modify_write_data(const atop_t& atop, const data_t& read_data, data_t& write_data, const len_t& len) {
  if (atop.transaction == NON_ATOMIC)
    return;
  if (atop.transaction == ATOMIC_SWAP)
    return;
  if (atop.transaction == ATOMIC_COMPARE) {
    assert(false && "atomic compare is handled by atop_compare_write_data");
    return;
  }

  atop_operation op = atop.operation;
  const std::array<atop_operation, 3> bitwise_ops = {
      ATOP_CLR,
      ATOP_EOR,
      ATOP_SET,
  };
  bool bitwise = std::find(bitwise_ops.begin(), bitwise_ops.end(), op) != bitwise_ops.end();

  if (!bitwise) {
    bool sign = op == ATOP_SMIN || op == ATOP_SMAX;

    switch (len) {
    case 1:
      if (sign)
        atop_arithmetic<std::int8_t>(read_data, write_data, op, len);
      else
        atop_arithmetic<std::uint8_t>(read_data, write_data, op, len);
      break;
    case 2:
      if (sign)
        atop_arithmetic<std::int16_t>(read_data, write_data, op, len);
      else
        atop_arithmetic<std::uint16_t>(read_data, write_data, op, len);
      break;
    case 4:
      if (sign)
        atop_arithmetic<std::int32_t>(read_data, write_data, op, len);
      else
        atop_arithmetic<std::uint32_t>(read_data, write_data, op, len);
      break;
    case 8:
      if (sign)
        atop_arithmetic<std::int64_t>(read_data, write_data, op, len);
      else
        atop_arithmetic<std::uint64_t>(read_data, write_data, op, len);
      break;
    default:
      assert(false && "unknown len");
    }

  } else {

    for (len_t i = 0; i < len; i++) {
      switch (op) {
      case ATOP_CLR:
        write_data[i] = read_data[i] & ~write_data[i];
        break;
      case ATOP_EOR:
        write_data[i] = read_data[i] ^ write_data[i];
        break;
      case ATOP_SET:
        write_data[i] = read_data[i] | write_data[i];
        break;
      default:
        assert(false && "unknown op");
      }
    }
  }
}

// AXI5 AtomicCompare (IHI0022 A7.4): AWADDR selects the compare lanes inside
// the 2*op_bytes window and the swap value occupies the other half. Only the
// addressed op_bytes are updated, and only when the compare matches. Both
// buffers are indexed from the addressed lane; swap_index locates the swap
// half after that rotation.
bool axi::atop_compare_write_data(data_t& read_data, data_t& write_data, strb_t& write_strb, const len_t& op_bytes, const data_width_t& swap_index) {
  const bool match = std::equal(read_data.begin(), std::next(read_data.begin(), op_bytes), write_data.begin());

  if (match)
    std::copy_n(std::next(write_data.begin(), swap_index), op_bytes, write_data.begin());

  for (std::size_t i = 0; i < write_strb.size(); i++)
    write_strb[i] = match && i < op_bytes && write_strb[i];

  std::fill(std::next(read_data.begin(), op_bytes), read_data.end(), 0);

  return match;
}

cvm::messenger::task<void> axi::a(const a_t& p) {
  // Device-attribute transactions are exempt from read-latency policing from
  // acceptance, not just while awaited: a device write queued ahead of a read
  // (waiting for W beats) already gates response production for that read.
  if (p.cache <= DEV_BUF)
    device_accesses_in_flight_.fetch_add(1, std::memory_order_relaxed);
  a_q_.enqueue(p);
  co_await (*this)();
  co_return;
}

cvm::messenger::task<void> axi::w(w_t&& p) {
  w_q_.enqueue(std::move(p));
  co_await (*this)();
  co_return;
}

std::pair<bool, axi::r_t> axi::r(bool block) {
  if (block)
    return std::make_pair(true, r_q_.dequeue());
  return r_q_.try_dequeue();
}

std::pair<bool, axi::b_t> axi::b() {
  return b_q_.try_dequeue();
}

void axi::reset() {
  a_q_.clear();
  w_q_.clear();
  r_q_.clear();
  b_q_.clear();
  burst_active_ = false;
  clear_device_accepts();
}

cvm::messenger::task<void> axi::operator()() {
  if (burst_active_)
    co_return;

  while (1) {
    a_t a;

    bool valid;
    std::tie(valid, a) = a_q_.try_peek();
    if (!valid)
      co_return;

    addr_t burst_len = a.len + 1;

    if (a.w && w_q_.size() < burst_len) {
      co_return;
    }

    burst_active_ = true;
    active_addr_ = a.addr;
    active_dev_attr_ = a.cache <= DEV_BUF;
    a_q_.dequeue();

    // Exclusive access monitor decision, taken once per transaction so that
    // every beat and the single B response share the same verdict.
    const eam_verdict eam_v = eam::instance().on_addr(a);

    addr_t num_bytes = 1 << a.size;
    addr_t aligned_addr = a.addr / num_bytes * num_bytes;
    data_width_t data_bus_bytes = data_width() / 8;

    addr_t addr = a.addr;
    bool aligned = addr == aligned_addr;
    addr_t dtsize = num_bytes * burst_len;

    addr_t lower_wrap_boundary, upper_wrap_boundary;
    if (a.burst == BURST_WRAP) {
      lower_wrap_boundary = addr / dtsize * dtsize;
      upper_wrap_boundary = lower_wrap_boundary + dtsize;
    }

    // Single write response for all write transfers. Give DECERR priority over SLVERR.
    axi::resp_t write_resp = RESP_OKAY;

    read_error_ranges read_error_hit;
    axi::resp_t burst_read_error = RESP_OKAY;
    err_beat_t read_err_beat = err_beat_;
    if (err_beat_ == err_beat_t::RANDOM) {
      if (!random_beat_seed_)
        random_beat_seed_ = cvm::rand::uniform_dist<std::uint64_t>()();
      // Keyed on the cacheline so repeated reads of a line see the same choice.
      static constexpr err_beat_t choices[] = {err_beat_t::LAST, err_beat_t::FIRST, err_beat_t::ALL};
      const addr_t cacheline = (addr & ~FLAGS_pa_mask) >> 6;
      read_err_beat = choices[(*random_beat_seed_ ^ cacheline) % std::size(choices)];
    }

    for (addr_t n = 1; n <= burst_len; n++) {

      addr_t lower_byte_lane = addr - addr / data_bus_bytes * data_bus_bytes;

      addr_t upper_byte_lane;
      if (aligned) {
        upper_byte_lane = lower_byte_lane + num_bytes - 1;
      } else {
        upper_byte_lane = aligned_addr + num_bytes - 1 - addr / data_bus_bytes * data_bus_bytes;
      }

      bool last = n == burst_len;

      if (1) {
        addr_t start = (addr / strobe_width()) * strobe_width() + lower_byte_lane;
        addr_t len = upper_byte_lane - lower_byte_lane + 1;

        axi::data_t read_data;
        uint8_t sysmod_read_resp = RESP_OKAY;
        if (!a.w || a.atop.transaction != NON_ATOMIC) {
          cvm::log(cvm::FULL, "[axi] ar: id={}, addr={:#x}, len={}, size={}. tr: len={}\n", a.id, start, a.len, a.size, len);
          auto read_result = co_await transactor::read(start, len);
          read_data = std::move(read_result.data);
          sysmod_read_resp = read_result.resp;
          read_data.resize(data_bus_bytes, 0);
        }

        if (a.w) {
          cvm::log(cvm::HIGH, "[axi] aw: id={}, addr={:#x}, len={}, size={}. tr: len={}\n", a.id, start, a.len, a.size, len);
          auto w = w_q_.dequeue();
          if (!!w.last != last) {
            cvm::log(cvm::ERROR, "[axi] w.last not set in for write to addr {:#x}\n", start);
          }

          // use std::shift_left in C++20
          std::rotate(
              std::begin(w.data),
              std::next(std::begin(w.data), lower_byte_lane),
              std::end(w.data));

          std::rotate(
              std::begin(w.strb),
              std::next(std::begin(w.strb), lower_byte_lane),
              std::end(w.strb));

          if (a.atop.transaction == ATOMIC_COMPARE) {
            assert(a.len == 0 && "atomic compare spanning multiple beats not supported");
            const len_t op_bytes = num_bytes / 2;
            const data_width_t swap_index = ((lower_byte_lane ^ op_bytes) + data_bus_bytes - lower_byte_lane) % data_bus_bytes;
            const bool match = atop_compare_write_data(read_data, w.data, w.strb, op_bytes, swap_index);
            cvm::log(cvm::HIGH, "[axi] atomic compare: id={}, addr={:#x}, op_bytes={}, match={}\n", a.id, start, op_bytes, match);
          } else {
            atop_modify_write_data(a.atop, read_data, w.data, len);
          }

          // A failed exclusive write is squashed: the W channel is still
          // drained above, but no write is signalled downstream to sysmod.
          //
          // For writes that are allowed, await the write so the sysmod/overlay
          // B-channel resp (e.g. DECERR from a rerouted MMR store) propagates
          // back into the DUT's store response. Error responses get priority
          // via OR (DECERR over SLVERR).
          if (eam_v.allow_write) {
            auto wresp = co_await transactor::write(
                start,
                len,
                w.data,
                w.strb);
            write_resp = axi::resp_t(uint8_t(write_resp) | uint8_t(wresp.resp));
          } else {
            cvm::log(cvm::HIGH, "[axi] eam squash write: id={}, addr={:#x}, len={}\n", a.id, start, len);
            // No device will take this write's device-window accept record: drop it.
            if (n == 1)
              take_device_accept(a.addr, true);
          }

          // Error lists hold STEE-agnostic PAs; strip the STEE distinction bit(s) before lookup
          const addr_t err_addr = addr & ~FLAGS_pa_mask;

          // Check and increment counters for error injection policies
          bool inject_slverr = last && error_en_ && slverr_list_.check_inject_error(err_addr, WRITE);
          bool inject_decerr = last && error_en_ && decerr_list_.check_inject_error(err_addr, WRITE);

          // Always increment counters for addresses in error ranges (regardless of injection)
          if (last && error_en_ && slverr_list_.find(err_addr)) {
            auto count = slverr_list_.incr_count(err_addr, WRITE);
            if (inject_slverr) {
              write_resp = axi::resp_t(uint8_t(write_resp) | uint8_t(RESP_SLVERR));
              cvm::log(cvm::HIGH, "[axi] slverr write resp addr={:#x} count={}\n", addr, count.value());
              num_slverr_resp_++;
            }
          }
          if (last && error_en_ && decerr_list_.find(err_addr)) {
            auto count = decerr_list_.incr_count(err_addr, WRITE);
            if (inject_decerr) {
              write_resp = axi::resp_t(uint8_t(write_resp) | uint8_t(RESP_DECERR));
              cvm::log(cvm::HIGH, "[axi] decerr write resp addr={:#x} count={}\n", addr, count.value());
              num_decerr_resp_++;
            }
          }
        }

        if (!a.w || (a.atop.transaction != NON_ATOMIC && a.atop.transaction != ATOMIC_STORE)) {
          // use std::shift_right in C++20
          std::rotate(
              std::begin(read_data),
              std::next(std::begin(read_data), data_bus_bytes - lower_byte_lane),
              std::end(read_data));

          // Resp: honor sysmod/overlay DECERR (etc.) before optional injection.
          axi::resp_t read_resp = eam_v.override_resp ? eam_v.resp : axi::resp_t(sysmod_read_resp);

          // Error lists hold STEE-agnostic PAs; strip the STEE distinction bit(s) before lookup
          const addr_t err_addr = addr & ~FLAGS_pa_mask;

          const bool first = n == 1;
          axi::resp_t injected_resp = RESP_OKAY;
          switch (read_err_beat) {
          case err_beat_t::LAST:
            if (last)
              injected_resp = read_error_resp(err_addr, read_error_hit);
            break;
          case err_beat_t::FIRST:
            if (first)
              injected_resp = read_error_resp(err_addr, read_error_hit);
            break;
          case err_beat_t::ALL:
            if (first)
              burst_read_error = read_error_resp(err_addr, read_error_hit);
            injected_resp = burst_read_error;
            break;
          case err_beat_t::ADDR:
            injected_resp = read_error_resp(err_addr, read_error_hit);
            break;
          case err_beat_t::RANDOM:
            break;
          }
          if (injected_resp != RESP_OKAY) {
            read_resp = injected_resp;
            cvm::log(cvm::HIGH, "[axi] {} read resp addr={:#x} beat={}/{}\n", injected_resp == RESP_DECERR ? "decerr" : "slverr", addr, n, burst_len);
          }
          if (last)
            advance_read_error_counts(read_error_hit);

          // Drop response (artificial hang scenario)
          bool drop_resp = hang_list_.find(addr);
          if (!drop_resp) {
            r_q_.enqueue(r_t(a.id, read_resp, read_data, last));
          }
          std::string d;
          if (cvm::logger::check_verbosity(cvm::FULL))
            for (int i = read_data.size() - 1; i >= 0; i--)
              d += fmt::format("{:02x}", read_data[i]);
          cvm::log(cvm::HIGH, "[axi] r: id={}, addr={:#x}, resp={}, last={}, len={}, size={}, data={}\n", a.id, addr, +read_resp, last, len, read_data.size(), d);
        }
      }

      if (a.burst != BURST_FIXED) {
        if (aligned) {
          addr = addr + num_bytes;
          if (a.burst == BURST_WRAP) {
            if (addr >= upper_wrap_boundary) {
              addr = lower_wrap_boundary;
            }
          }
        } else {
          addr = aligned_addr + num_bytes;
          aligned = true;
        }
      }
    }

    // We should only generate a single B response regardless of burst length.
    if (a.w) {
      // Apply the exclusive access verdict only if no error was injected, so
      // SLVERR/DECERR keep priority (they are OR-ed into write_resp above).
      if (eam_v.override_resp && write_resp == RESP_OKAY) {
        write_resp = eam_v.resp;
      }
      b_q_.enqueue(b_t(a.id, write_resp));
      cvm::log(cvm::HIGH, "[axi] b: id={}, resp={}\n", a.id, write_resp);
    }

    if (a.cache <= DEV_BUF)
      device_accesses_in_flight_.fetch_sub(1, std::memory_order_relaxed);
    burst_active_ = false;
  }
}
