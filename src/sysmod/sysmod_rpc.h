// SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>
#include "cvm/messenger.hpp"
#include "src/sysmod/device.h"
CVM_MESSENGER_procedure_call(sysmod_eot, void(uint64_t, size_t, device::data_t& data_t));                                         // sysmod - eot interface
CVM_MESSENGER_procedure_call(sysmod_secure_mem, void(uint64_t&, uint64_t&));                                                      // RPC to get secure region bounds
CVM_MESSENGER_procedure_call(sysmod_backdoor_write, void(transactor::write_t&));                                                  // sysmod - snoop_gen interface
CVM_MESSENGER_procedure_call(sysmod_backdoor_write_boot, void(uint64_t, uint32_t, const device::data_t&, const device::strb_t&)); // sysmod_core_agent - sysmod interface
CVM_MESSENGER_procedure_call(sysmod_get_boot_addr, uint64_t());                                                                   // sysmod_core_agent - sysmod interface
CVM_MESSENGER_procedure_call(sysmod_is_rerouted, bool(uint64_t));                                                                 // sysmod - reroute query for AXI traffic
CVM_MESSENGER_procedure_call(sysmod_add_device, void(std::shared_ptr<device>));                                                   // project device registration; memmap entry of type "external" reserves the address range