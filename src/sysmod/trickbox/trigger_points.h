// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <vector>
#include "src/sysmod/trickbox/subdevice.h"

// Byte-addressable window holding the per-hart trigger-point blocks that the
// standalone ISS pass leaves for the test to read back.
class trigger_points : public subdevice {
public:
  static constexpr uint64_t OFFSET = 0x70000;
  static constexpr uint64_t SIZE = 0x8000;

  trigger_points(const std::string& tag, uint64_t addr, cvm::topology::loc_t loc);

  void read_dev(uint64_t addr, size_t length, data_t& data) override;
  void write(uint64_t addr, size_t length, const data_t& data, const strb_t& strb) override;
  void reset() override {}

private:
  std::vector<uint8_t> mem_;
};
