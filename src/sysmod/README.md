# SYSMOD

The **system model**: a software model of the platform surrounding the RISC-V core. It owns the global address map, routes bus transactions to the right device model, and advances time-based devices (timers, interrupts, debug).

## What it does

The DUT's AXI bus traffic arrives (via the transactors) as C++ read/write transactions. `sysmod` looks up the target address in the memory map and dispatches the request to the device that owns that range. Devices model the behavior of real platform peripherals — memory, timers, interrupt controllers, the debug module, host interface, etc. — so the core sees a realistic system without needing the full RTL of those blocks.

```
                                                          ┌─────────────────── sysmod ───────────────────┐
                                                          │                     ┌──► mem                 │
  ____  _   _ _____                                       │                     ├──► clint / aclint      │
 |  _ \| | | |_   _|  ──AXI──►  transactor  ──C++ txn──►  │  address decode ────┼──► aplic               │
 | | | | | | | | |    ◄───────   (rd/wr)   ◄───────────   │     (dev(addr))     ├──► htif                │
 | |_| | |_| | | |                                        │                     ├──► dm                  │
 |____/ \___/  |_|    ◄─────── interrupt lines ◄───────   ┤                     ├──► trickbox            │
                                                          │                     └──► ...                 │
                                                          │                                              │
                                                          │  tick() ──► timers / interrupts              │
                                                          │                                              │
                                                          └──────────────────────────────────────────────┘
```

## Device models

| Directory | Models |
|-----------|--------|
| `mem/` | Main memory backing store |
| `clint/` | Core-Local Interruptor (mtime/mtimecmp timer + software interrupts) |
| `aclint/` | Advanced CLINT timer/IPI device |
| `aplic/` | Advanced Platform-Level Interrupt Controller |
| `dm/` | RISC-V Debug Module (halt/resume, DMI access) |
| `htif/` | Host Target Interface (console + test termination) |
| `trickbox/` | Test backdoor "magic" device: interrupt injection, DMA, event triggers, microcode/RAS/IO-coherency helpers |
| `io_dev/` | Generic memory-mapped I/O device |
| `mmr_txn_router/` | Routes memory-mapped register transactions |
| `sep_entropy_fifo/` | Entropy source FIFO model |
| `heartbeat/` | Periodic liveness/progress indicator |
| `null_dev/` | Fallback device for unmapped addresses |

## Project-defined ACLINT MMRs

The `aclint` device models `mtime` and `mtimecmp`. A project lists its other registers in a JSON file passed with `+aclint_mmr_json_path`; each one is plain 64-bit storage with no side effects, accessed 4 or 8 bytes at a time. An offset that is neither built in nor listed, a write to an `ro` entry, and any other access size answer DECERR.

```json
[
  { "name": "scratch", "offset": "0x100" },
  { "name": "id",      "offset": "0x108", "reset": "0x1234", "access": "ro" },
  { "name": "ctrl",    "offset": "0x110", "wmask": "0xff" },
  { "name": "slot",    "offset": "0x200", "count": 4 }
]
```

| Key | Default | Meaning |
|-----|---------|---------|
| `name` | required | Register name, used in logs |
| `offset` | required | Offset from the device base, 8-byte aligned |
| `count` | 1 | Number of consecutive registers, 8 bytes apart, named `<name>0`, `<name>1`, ... |
| `reset` | 0 | Value held until the first write |
| `wmask` | all ones | Bits a write can change |
| `access` | `rw` | `rw`, or `ro` to answer a write with DECERR |

## ACLINT time broadcast

A write to `mtime` is broadcast to each hart's CTIME register through the sysmod AXI master. Nothing about the target design is built in; a project describes it with flags, usually from its flagfile.

| Flag | Default | Meaning |
|------|---------|---------|
| `aclint_ctime_addr`, `aclint_ctime_hart_stride` | 0 | Hart 0 CTIME address and the step to the next hart's; the broadcast covers harts 0 to `num_harts` - 1; address 0 disables it |
| `aclint_time_cfg_csr_addr` | 0 | Hart CSR that selects the mode and the tick increment; 0 keeps the single-write broadcast and the default increment |
| `aclint_time_cfg_csr_reset` | 0 | Reset value of that CSR |
| `aclint_time_cfg_single_step_bit` | 0 | Bit of that CSR: set writes `mtime` to CTIME, clear selects the two-phase sync |
| `aclint_time_cfg_incr_lsb`, `aclint_time_cfg_incr_width` | 0 | Tick increment field; a field value of 0 selects the default increment |
| `aclint_local_sync_latency` (Y), `aclint_timer_update_latency` (Z) | 0 | Two-phase sync: CTIME is written with `mtime + Y` and the commit strobe fires at `mtime + Y - Z` |
| `aclint_sync_stage_ref_cycles` | 0 | Reference cycles between the CTIME writes and the first commit evaluation |
| `aclint_sync_strobe_cycles` | 1 | Commit strobe width in model clock cycles |
| `aclint_num_mtimecmp` | hart count | Per-hart `mtimecmp` registers, populated or not |
| `aclint_shared_mtimecmp_offset` | none | One more `mtimecmp` register, not tied to a hart; storage only, it raises no interrupt |

## Project-defined devices

A project can add its own device model without modifying `sysmod`. The device derives from `device` (see `device.h`), and is handed to `sysmod` through the `sysmod_add_device` RPC declared in `sysmod_rpc.h`. The RPC is registered in the `sysmod` constructor, so it may be called from any registry component's `configure()` regardless of registration order. Calling it from a constructor is not supported.

1. Reserve the address range in `memmap.json` with the type `external`. The crossbar address rules are generated from the memmap, so an unreserved range never reaches `sysmod`.

```json
{ "base": "0x91000000", "size": "0x1000", "type": "external", "tag": "scratch0" }
```

2. Construct the device and register it from the project component's `configure()`:

```cpp
#include "sysmod/sysmod_rpc.h"

void my_agent::configure() {
  auto sysmod_loc = cvm::topology::get_from_hierarchy("TOP.PLATFORM.SYSMOD", 0);
  auto dev = std::make_shared<scratch_dev>("scratch0", 0x91000000, 0x1000, sysmod_loc);
  cvm::registry::messenger.call<sysmod_add_device>(sysmod_loc, dev);
}
```

`sysmod` calls `configure()` on the device, then includes it in address decode, tag lookup, and all `tick` variants alongside the memmap-composed devices. A sized device is rejected with an error unless its whole range lies inside one memmap entry of type `external` and it overlaps no other registered device. A device with `size` 0 is tick-only and needs no memmap entry. Tags must be unique across all devices. Construct a fresh device object on every `configure()` call; re-registering an object that survived a registry rebuild would connect its handlers twice. The project library depends on `@rv_tester//src/sysmod:device`, `@rv_tester//src/sysmod:sysmod_params`, and `@rv_tester//src/common:common`.
