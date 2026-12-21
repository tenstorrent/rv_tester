# SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
# SPDX-License-Identifier: Apache-2.0

"""sv_lint: runs rvt_lint over a verilog_library and its dependencies.

Building the target fails when the report contains an error.
"""

load("@rules_verilog//verilog:defs.bzl", "VerilogInfo")

_SOURCE_EXTENSIONS = ("sv", "v")

def _sv_lint_impl(ctx):
    info = ctx.attr.module[VerilogInfo]
    files = info.srcs.to_list()
    top = ctx.attr.top or info.top_module
    if not top:
        fail("sv_lint needs `top`, or a `module` that sets top_module")
    report = ctx.actions.declare_file(ctx.label.name + ".rpt")

    args = ctx.actions.args()
    args.add("--config", ctx.file.config)
    args.add("--report", report)
    args.add("--")
    # Macros defined in one source are used by the sources listed after it.
    args.add("--single-unit")
    args.add("--top", top)
    args.add_all(info.includes, before_each = "-I")
    args.add_all(ctx.attr.defines, format_each = "-D%s")
    args.add_all(ctx.attr.slang_opts)
    args.add_all([f for f in files if f.extension in _SOURCE_EXTENSIONS])

    ctx.actions.run(
        executable = ctx.executable._linter,
        arguments = [args],
        inputs = files + [ctx.file.config],
        outputs = [report],
        mnemonic = "RvtLint",
        progress_message = "rvt_lint %{label}",
    )
    return [DefaultInfo(files = depset([report]))]

sv_lint = rule(
    implementation = _sv_lint_impl,
    attrs = {
        "module": attr.label(mandatory = True, providers = [VerilogInfo], doc = "verilog_library to lint, with its dependencies"),
        "top": attr.string(doc = "top module; defaults to the module's top_module"),
        "defines": attr.string_list(doc = "preprocessor defines, NAME or NAME=VALUE"),
        "slang_opts": attr.string_list(doc = "extra slang command-line options"),
        "config": attr.label(default = "//scripts/rvt_lint:rvt_lint.json", allow_single_file = [".json"]),
        "_linter": attr.label(default = "//scripts/rvt_lint", executable = True, cfg = "exec"),
    },
)
