#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
# SPDX-License-Identifier: Apache-2.0

"""rvt_lint: SystemVerilog lint for rv_tester, built on slang.

The design is elaborated once with every slang warning enabled. slang's own
diagnostics provide the structural checks (width mismatches, unused and
undriven signals, unconnected ports, inferred latches, multiple drivers);
``rules.py`` adds the checks slang has no warning for. The JSON config assigns
each rule a severity, lists paths that are not checked, and holds the waivers.

Usage:
  rvt_lint.py --config rvt_lint.json -- <slang arguments>
  rvt_lint.py --list-rules
"""

import argparse
import fnmatch
import json
import os
import re
import shlex
import sys
from collections import Counter
from dataclasses import dataclass, field
from pathlib import Path

import pyslang

from rules import RULES

SEVERITIES = ("error", "warning", "off")
ELABORATION_ERROR = "slang-error"
BAD_WAIVER = "waiver_format"

_INLINE_WAIVER = re.compile(
    r"//\s*rvt_lint:\s*(waive-start|waive-stop|waive)\b\s*([^\n]*)"
)


@dataclass(frozen=True)
class Violation:
    rule: str
    severity: str
    path: str
    line: int
    column: int
    message: str
    macros: tuple = ()
    origin: str = ""

    def render(self):
        return f"{self.path}:{self.line}:{self.column}: {self.severity}: [{self.rule}] {self.message}"


@dataclass
class Design:
    compilation: object
    trees: list
    source_manager: object
    paths: object


@dataclass
class FileWaiver:
    rule: str
    file: str
    reason: str
    line: int = 0
    match: str = ""
    macro: str = ""
    hits: int = 0

    def covers(self, violation):
        if self.rule not in ("*", violation.rule):
            return False
        if not _path_matches(violation.path, self.file):
            return False
        if self.line and self.line != violation.line:
            return False
        if self.macro and self.macro not in violation.macros:
            return False
        return not self.match or re.search(self.match, violation.message) is not None


@dataclass
class Config:
    default_severity: str = "warning"
    severities: dict = field(default_factory=dict)
    suppress_paths: list = field(default_factory=list)
    intentionally_unused: str = ""
    waivers: list = field(default_factory=list)

    def severity(self, rule_id):
        return self.severities.get(rule_id, self.default_severity)


def _path_matches(path, pattern):
    """Directory prefixes end in '/'; anything else is a glob on the path."""
    if pattern.endswith("/"):
        return path.startswith(pattern) or ("/" + pattern) in path
    return fnmatch.fnmatch(path, pattern) or fnmatch.fnmatch(path, "*/" + pattern)


def load_config(path):
    raw = json.loads(Path(path).read_text())
    config = Config(
        default_severity=raw.get("default_severity", "warning"),
        suppress_paths=raw.get("suppress_paths", []),
        intentionally_unused=raw.get("intentionally_unused", ""),
    )
    for rule_id, entry in raw.get("rules", {}).items():
        config.severities[rule_id] = entry["severity"]
    for severity in [config.default_severity, *config.severities.values()]:
        if severity not in SEVERITIES:
            sys.exit(f"rvt_lint: {path}: unknown severity '{severity}'")
    engine = pyslang.DiagnosticEngine(pyslang.SourceManager())
    for rule_id in config.severities:
        if rule_id not in RULES and not engine.findFromOptionName(rule_id):
            sys.exit(f"rvt_lint: {path}: unknown rule '{rule_id}'")
    for entry in raw.get("waivers", []):
        if not entry.get("reason", "").strip():
            sys.exit(f"rvt_lint: {path}: waiver {entry} has no reason")
        config.waivers.append(
            FileWaiver(
                rule=entry["rule"],
                file=entry["file"],
                reason=entry["reason"],
                line=entry.get("line", 0),
                match=entry.get("match", ""),
                macro=entry.get("macro", ""),
            )
        )
    return config


def compile_design(slang_args):
    driver = pyslang.driver.Driver()
    driver.addStandardArgs()
    command = shlex.join(["slang", "-Weverything", *slang_args])
    if not (driver.parseCommandLine(command) and driver.processOptions()):
        sys.exit("rvt_lint: slang rejected the command line")
    if not driver.parseAllSources():
        sys.exit("rvt_lint: slang could not read the sources")
    compilation = driver.createCompilation()
    diagnostics = list(compilation.getAllDiagnostics())
    diagnostics += list(driver.runAnalysis(compilation).getDiagnostics())
    design = Design(compilation, list(driver.syntaxTrees), driver.sourceManager, PathNames(slang_args))
    return design, diagnostics, driver.diagEngine


class PathNames:
    """Maps the paths slang reports back to the paths given on the command line.

    slang reports a symlinked source by its resolved location, which in a
    bazel sandbox is outside the execution root and differs between machines.
    """

    def __init__(self, slang_args):
        self._files = {}
        self._directories = {}
        for arg in slang_args:
            candidates = [arg]
            if arg.startswith("+incdir+"):
                candidates = arg.split("+")[2:]
            elif arg.startswith("-I") and len(arg) > 2:
                candidates = [arg[2:]]
            for candidate in candidates:
                if os.path.isfile(candidate):
                    self._files[os.path.realpath(candidate)] = candidate
                    self._directories.setdefault(
                        os.path.dirname(os.path.realpath(candidate)), os.path.dirname(candidate)
                    )
                elif os.path.isdir(candidate):
                    self._directories[os.path.realpath(candidate)] = candidate
        self._directories.setdefault(os.path.realpath(os.getcwd()), "")

    def given(self, reported):
        resolved = os.path.realpath(reported)
        if resolved in self._files:
            return self._files[resolved]
        directory = os.path.dirname(resolved)
        while directory not in self._directories:
            parent = os.path.dirname(directory)
            if parent == directory:
                return reported
            directory = parent
        return os.path.join(self._directories[directory], os.path.relpath(resolved, directory))


def _locate(design, location):
    """Return (path, line, column, macros, origin) of the outermost expansion site.

    ``origin`` is the file the flagged text was written in, which for macro
    body text is the file holding the macro definition.
    """
    source_manager = design.source_manager
    origin = design.paths.given(
        str(source_manager.getFileName(source_manager.getFullyOriginalLoc(location)))
    )
    macros = []
    while source_manager.isMacroLoc(location):
        if not source_manager.isMacroArgLoc(location):
            macros.append(str(source_manager.getMacroName(location)))
        location = source_manager.getExpansionLoc(location)
    return (
        design.paths.given(str(source_manager.getFileName(location))),
        source_manager.getLineNumber(location),
        source_manager.getColumnNumber(location),
        tuple(macros),
        origin,
    )


_QUOTED_NAME = re.compile(r"'([^']+)'")


def _dpi_exports(design):
    exported = set()

    def visit_node(node):
        if node.kind == pyslang.syntax.SyntaxKind.DPIExport:
            exported.add(node.name.valueText)

    for tree in design.trees:
        tree.root.visit(visit_node)
    return exported


def _is_intentional(rule_id, message, exported, config):
    if not rule_id.startswith("unused-"):
        return False
    named = _QUOTED_NAME.search(message)
    if not named:
        return False
    # A DPI export is called from C++, which slang does not see.
    if rule_id == "unused-subroutine" and named.group(1) in exported:
        return True
    return bool(
        config.intentionally_unused and re.search(config.intentionally_unused, named.group(1))
    )


def slang_violations(design, diagnostics, engine, config):
    hard_errors = (pyslang.DiagnosticSeverity.Error, pyslang.DiagnosticSeverity.Fatal)
    violations = []
    exported = _dpi_exports(design)
    for diagnostic in diagnostics:
        rule_id = str(engine.getOptionName(diagnostic.code)) or ELABORATION_ERROR
        if engine.getSeverity(diagnostic.code, diagnostic.location) in hard_errors:
            # slang lets a named error be downgraded; an unnamed one is always fatal.
            severity = config.severities.get(rule_id, "error")
            if rule_id == ELABORATION_ERROR:
                severity = "error"
        else:
            severity = config.severity(rule_id)
        if severity == "off":
            continue
        message = engine.formatMessage(diagnostic)
        if _is_intentional(rule_id, message, exported, config):
            continue
        path, line, column, macros, origin = _locate(design, diagnostic.location)
        violations.append(
            Violation(rule_id, severity, path, line, column, message, macros, origin)
        )
    return violations


def custom_violations(design, config):
    violations = []
    for rule_id, (check, _summary) in RULES.items():
        severity = config.severity(rule_id)
        if severity == "off":
            continue

        def report(location, message, rule_id=rule_id, severity=severity):
            path, line, column, macros, origin = _locate(design, location)
            violations.append(
                Violation(rule_id, severity, path, line, column, message, macros, origin)
            )

        check(design, report)
    return violations


def _parse_inline_waivers(path):
    """Return (ranges, format_errors); a range is (rules, first_line, last_line)."""
    try:
        lines = Path(path).read_text(errors="replace").splitlines()
    except OSError:
        return [], []
    ranges = []
    format_errors = []
    open_blocks = []
    for number, text in enumerate(lines, start=1):
        found = _INLINE_WAIVER.search(text)
        if not found:
            continue
        kind, rest = found.groups()
        rule_text, _, reason = rest.partition("--")
        rules = frozenset(re.split(r"[,\s]+", rule_text.strip())) - {""}
        if not rules:
            format_errors.append((number, "waiver names no rule"))
            continue
        if kind == "waive-stop":
            for index in range(len(open_blocks) - 1, -1, -1):
                if open_blocks[index][0] & rules:
                    opened_rules, first = open_blocks.pop(index)
                    ranges.append((opened_rules, first, number))
                    break
            else:
                format_errors.append((number, "waive-stop without a matching waive-start"))
            continue
        if not reason.strip():
            format_errors.append((number, "waiver has no reason after '--'"))
            continue
        if kind == "waive-start":
            open_blocks.append((rules, number))
        else:
            comment_only = not text[: found.start()].strip()
            ranges.append((rules, number, number + 1 if comment_only else number))
    for rules, first in open_blocks:
        format_errors.append((first, "waive-start is never closed"))
    return ranges, format_errors


def apply_waivers(violations, config, checked_paths):
    """Return (kept, waived); format errors in waiver comments join ``kept``."""
    inline = {}
    kept = []
    for path in sorted(checked_paths):
        ranges, format_errors = _parse_inline_waivers(path)
        inline[path] = ranges
        for line, message in format_errors:
            kept.append(Violation(BAD_WAIVER, "error", path, line, 1, message))
    waived = []
    for violation in violations:
        in_source = violation.rule != ELABORATION_ERROR and any(
            violation.rule in rules and first <= violation.line <= last
            for rules, first, last in inline.get(violation.path, [])
        )
        in_config = False
        for waiver in config.waivers:
            if waiver.covers(violation):
                waiver.hits += 1
                in_config = True
        (waived if in_source or in_config else kept).append(violation)
    return kept, waived


def _dedupe(violations):
    # A module instantiated N times reports each of its violations N times.
    return sorted(set(violations), key=lambda v: (v.path, v.line, v.column, v.rule, v.message))


def _summary(kept, waived, config):
    lines = ["", "rvt_lint summary", f"{'rule':<32}{'severity':<10}{'open':>6}{'waived':>8}"]
    open_counts = Counter(v.rule for v in kept)
    waived_counts = Counter(v.rule for v in waived)
    severity_of = {v.rule: v.severity for v in [*waived, *kept]}
    for rule_id in sorted(set(open_counts) | set(waived_counts)):
        lines.append(
            f"{rule_id:<32}{severity_of[rule_id]:<10}{open_counts[rule_id]:>6}{waived_counts[rule_id]:>8}"
        )
    errors = sum(1 for v in kept if v.severity == "error")
    lines.append(f"{errors} error(s), {len(kept) - errors} warning(s), {len(waived)} waived")
    for waiver in config.waivers:
        if not waiver.hits:
            lines.append(f"unused waiver: rule={waiver.rule} file={waiver.file} ({waiver.reason})")
    return lines


def lint(slang_args, config):
    design, diagnostics, engine = compile_design(slang_args)
    violations = slang_violations(design, diagnostics, engine, config)
    violations += custom_violations(design, config)
    def suppressed(path):
        return any(_path_matches(path, pattern) for pattern in config.suppress_paths)

    violations = [
        v
        for v in _dedupe(violations)
        if v.rule == ELABORATION_ERROR or not (suppressed(v.path) or suppressed(v.origin))
    ]
    checked_paths = set()
    for tree in design.trees:
        token = tree.root.getFirstToken()
        if token:
            path = design.paths.given(str(design.source_manager.getFileName(token.location)))
            if not suppressed(path):
                checked_paths.add(path)
    checked_paths |= {v.path for v in violations if v.rule != ELABORATION_ERROR}
    kept, waived = apply_waivers(violations, config, checked_paths)
    return _dedupe(kept), waived


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    own_args, slang_args = argv, []
    if "--" in argv:
        split = argv.index("--")
        own_args, slang_args = argv[:split], argv[split + 1 :]
    parser = argparse.ArgumentParser(prog="rvt_lint", description=__doc__.splitlines()[0])
    parser.add_argument("--config", help="rule severities, suppressed paths and waivers (JSON)")
    parser.add_argument("--report", help="also write the report to this file")
    parser.add_argument("--list-rules", action="store_true", help="print the rv_tester rules and exit")
    args = parser.parse_args(own_args)

    if args.list_rules:
        for rule_id, (_check, summary) in sorted(RULES.items()):
            print(f"{rule_id:<24}{summary}")
        print("Every slang warning name (slang -Weverything) is also a rule ID.")
        return 0
    if not slang_args:
        parser.error("pass the slang arguments after '--'")

    config = load_config(args.config) if args.config else Config()
    kept, waived = lint(slang_args, config)
    summary = _summary(kept, waived, config)
    report = [v.render() for v in kept] + summary
    if args.report:
        # The console shows what fails the run; the backlog of warnings is in the file.
        Path(args.report).write_text("\n".join(report) + "\n")
        report = [v.render() for v in kept if v.severity == "error"] + summary
    print("\n".join(report))
    return 1 if any(v.severity == "error" for v in kept) else 0


if __name__ == "__main__":
    sys.exit(main())
