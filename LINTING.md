<!--
SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
SPDX-License-Identifier: Apache-2.0
-->

# Linting

CI runs every check below in the `lint` job of `.github/workflows/ci.yml`.

## C++

| Check | Command | Configuration |
|---|---|---|
| Formatting | `git ls-files '*.cpp' '*.cc' '*.h' '*.hpp' \| xargs clang-format --Werror --dry-run` | `.clang-format`, `.clang-format-ignore` |
| Static analysis | `bazel-7 build <target> --config=bzlmod --config=clang-tidy` | `.clang-tidy` |
| Duplicate plusargs | `python3 scripts/plusarg_lint.py` | |

`.clang-format-ignore` excludes the vendored sources: `remote_bitbang.*`,
`SimDTM.*`, `SimJTAG.*`, `sim_spike.*`, `pcg_*.hpp`, `parser.hpp` and
`svdpi.h`, all under `src/common/`.

### clang-tidy

CI analyses every C++ source under `//src/...`, `//scripts/...` and the
software, transactor, delay-response and FIFO testbenches. There are no open
findings, and `WarningsAsErrors: '*'` makes any new one fail the build.

Headers are analysed through the sources that include them
(`HeaderFilterRegex`). `bazel/bazel_clang_tidy_skip_headers.patch` stops the
aspect from also compiling each header alone, because several depend on
per-harness generated includes. Generated headers (`rv_tester_transactions.hpp`,
`project_overrides.h`, Verilator models) and the vendored sources are excluded;
`//src/common:common` is tagged `no-clang-tidy` because both of its sources are
vendored.

Check families enabled: `bugprone-*`, `performance-*`, `cert-*`, and selected
`modernize-*`, `readability-*`, `misc-*` and `cppcoreguidelines-*` checks.
Checks turned off for a reason specific to this code base:

| Check | Reason |
|---|---|
| `clang-analyzer-*` | Path-sensitive analysis takes tens of minutes per file on the coroutine-heavy sources. |
| `cert-err58-cpp` | gflags `DEFINE_*` and registry objects are static by design. |
| `cert-err33-c` | Unchecked `fclose`/`fflush`/`write` results in teardown and crash-handler paths. |
| `cert-dcl59-cpp` | Headers hold per-translation-unit constants in unnamed namespaces. |
| `cert-dcl37-c`, `cert-dcl51-cpp` | Aliases of `bugprone-reserved-identifier`; names follow the DPI and Verilator conventions. |
| `cert-int09-c` | Enumerator style only. |
| `performance-enum-size` | Enum width follows the DPI and RTL field widths. |
| `performance-inefficient-string-concatenation` | Only fires on log and setup paths. |

Suppress a single finding with `// NOLINTNEXTLINE(<check>): <reason>`.

## SystemVerilog: rvt_lint

`scripts/rvt_lint` elaborates a testbench with [slang](https://sv-lang.com)
and reports two kinds of finding:

- **slang diagnostics.** Every slang warning is enabled. These are the
  structural checks: width mismatches, unused and undriven signals,
  unconnected ports, inferred latches, incomplete `case` statements.
- **rv_tester rules** in `scripts/rvt_lint/rules.py`, for what slang has no
  warning for.

Verilator's own `-Wall` warnings still apply when a testbench is built; the
flags are in `test/verilator.bzl`.

### Running it

```bash
bazel-7 build --config=bzlmod //test/sw_testbench/verilator:sw_2c_lint
```

There is one target per harness size: `sw_1c_lint`, `sw_2c_lint`, `sw_8c_lint`
and `sw_16c_lint`. CI builds all four.

The build fails if any finding has severity `error`. Errors and a per-rule
summary go to the console. The full list, warnings included, is written to
`bazel-bin/test/sw_testbench/verilator/sw_2c_lint.rpt`.

To lint another testbench, add an `sv_lint` target next to its
`verilog_library`:

```python
load("//scripts/rvt_lint:defs.bzl", "sv_lint")

sv_lint(
    name = "my_tb_lint",
    module = ":my_tb_top",
    defines = ["SOME_DEFINE"],
)
```

### Rules

A rule ID is either a slang warning name (`slang -Weverything`, written with
hyphens) or an rv_tester rule (written with underscores):

| rv_tester rule | Finding |
|---|---|
| `blocking_in_seq` | Blocking assignment to a non-local variable in a clocked block |
| `nonblocking_in_comb` | Nonblocking assignment in a combinational block |
| `logical_not_multibit` | `!` applied to a multi-bit operand |
| `param_naming` | Value parameter that is neither `ALL_CAPS` nor `UpperCamelCase`, or type parameter that is neither `ALL_CAPS` nor `lower_case_t` |
| `wildcard_port_conn` | Instance connected with `.*` |

`bazel-7 run --config=bzlmod //scripts/rvt_lint -- --list-rules` prints them.

For readers used to SpyGlass, the nearest equivalents are:

| SpyGlass | rvt_lint rule |
|---|---|
| W164a, W164b (assignment width mismatch) | `width-trunc`, `width-expand` |
| W110 (port connection width mismatch) | `port-width-trunc`, `port-width-expand` |
| W116, W362 (operand width mismatch) | `arith-op-mismatch`, `bitwise-op-mismatch`, `comparison-mismatch` |
| W18 (latch inferred) | `inferred-latch` |
| W71 (`case` without `default`) | `case-default` |
| W336 (blocking assignment in sequential block) | `blocking_in_seq` |
| W414 (nonblocking assignment in combinational block) | `nonblocking_in_comb` |
| W287a, W287b (instance port not connected) | `unconnected-input-port`, `unconnected-output-port`, `empty-input-connection`, `empty-output-connection` |
| W240 (input never read) | `unused-port` |
| W528 (set but never read) | `unused-but-set-variable` |
| W123 (read but never set) | `unassigned-variable`, `undriven-net` |
| W120, W175 (declared but never used) | `unused-variable`, `unused-net`, `unused-parameter` |

There is no clock-domain or reset-domain crossing analysis.

### Configuration

`scripts/rvt_lint/rvt_lint.json`:

| Key | Meaning |
|---|---|
| `rules.<id>.severity` | `error`, `warning` or `off` |
| `default_severity` | Severity of every rule not listed under `rules` |
| `suppress_paths` | Paths that are not checked: a directory prefix ending in `/`, or a glob. Third-party (`external/`) and generated (`bazel-out/`) sources are listed here. A finding inside a macro expansion is also dropped when the macro is defined in one of these paths. |
| `intentionally_unused` | Regular expression; an `unused-*` finding on a matching name is dropped. Set to `^_?unused`, so `unused_foo` and `_unused` mark a deliberate sink. |
| `waivers` | Waivers kept outside the source, see below |

The code base has no open findings, so `default_severity` is `error` and any
new finding fails the build. Three rules are off:

- `unused-package-parameter` and `unused-package-typedef`: the packages are
  the interface to DUT harnesses, which the lint does not see.
- `empty-output-connection`: `.port()` is how an output is left open on
  purpose. An output missing from the port list is still reported as
  `unconnected-output-port`.

A function named in an `export "DPI-C"` is never reported as
`unused-subroutine`, since its caller is C++.

### Waivers

In the source, with a reason after `--`:

```systemverilog
// rvt_lint: waive blocking_in_seq -- sampled by the DPI call on the same edge
always_ff @(posedge clk) count = count + 1;

// rvt_lint: waive-start width-expand, sign-conversion -- reason
...
// rvt_lint: waive-stop width-expand
```

`waive` on a line of its own covers the next line; at the end of a line it
covers that line. A waiver without a reason, an unclosed `waive-start` or an
unmatched `waive-stop` is reported as `waiver_format` and fails the run.

In `rvt_lint.json`, for code that should not carry a comment:

```json
{"rule": "width-expand", "file": "src/pmu/*.sv", "match": "from 4 to 8", "line": 120,
 "reason": "why this is acceptable"}
```

`rule` and `file` are required, and `reason` must not be empty. `match` (a
regular expression on the message), `line` and `macro` (the finding is inside
an expansion of that macro) narrow the waiver. A waiver that
matched nothing is listed as `unused waiver` in the summary. Elaboration
errors that slang gives no name (`slang-error`) can only be waived here.

### Adding a rule

Add a function decorated with `@rule("<id>", "<summary>")` to `rules.py`, add
a line that triggers it to `testdata/rules.sv` with `// expect: <id>`, and run
`bazel-7 test --config=bzlmod //scripts/rvt_lint:rvt_lint_test`.
