// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

#include "src/sysmod/trickbox/trigger_points.h"

trigger_points::trigger_points(const std::string& tag, uint64_t addr, cvm::topology::loc_t loc)
    : subdevice(tag, addr, SIZE, loc), mem_(SIZE, 0) {
}

void trigger_points::read_dev(uint64_t addr, size_t length, data_t& data) {
  if (not has_addr(addr))
    return;
  for (size_t i = 0; i < length && has_addr(addr + i) && i < data.size(); i++)
    data[i] = mem_[addr + i - this->addr()];
}

void trigger_points::write(uint64_t addr, size_t length, const data_t& data, const strb_t& strb) {
  if (not has_addr(addr))
    return;
  for (size_t i = 0; i < length && has_addr(addr + i) && i < data.size(); i++)
    if (i >= strb.size() || strb[i])
      mem_[addr + i - this->addr()] = data[i];
}
