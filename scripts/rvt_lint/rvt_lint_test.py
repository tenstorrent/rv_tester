# SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
# SPDX-License-Identifier: Apache-2.0

import re
import unittest
from collections import defaultdict
from pathlib import Path

import rvt_lint

FIXTURE = Path(__file__).parent / "testdata" / "rules.sv"
FIXTURE_LINES = FIXTURE.read_text().splitlines()
NO_REASON_WAIVER = FIXTURE_LINES.index("  // rvt_lint: waive blocking_in_seq") + 1


def expected_rules():
    expected = defaultdict(set)
    for number, text in enumerate(FIXTURE_LINES, start=1):
        found = re.search(r"//\s*expect:\s*(.*)$", text)
        if found:
            expected[number] = set(found.group(1).split())
    expected[NO_REASON_WAIVER].add(rvt_lint.BAD_WAIVER)
    return dict(expected)


def make_config(**overrides):
    """Only the rules the fixture names are enabled."""
    named = set().union(*expected_rules().values())
    config = rvt_lint.Config(
        default_severity="off",
        severities={rule: "warning" for rule in named},
        intentionally_unused="^_?unused",
    )
    for key, value in overrides.items():
        setattr(config, key, value)
    return config


def run(config):
    return rvt_lint.lint([str(FIXTURE), "--top", "rules_top"], config)


class RvtLintTest(unittest.TestCase):
    maxDiff = None

    def test_rules_fire_on_marked_lines_only(self):
        kept, _waived = run(make_config())
        reported = defaultdict(set)
        for violation in kept:
            reported[violation.line].add(violation.rule)
        self.assertEqual(expected_rules(), dict(reported))

    def test_inline_waivers_are_counted(self):
        _kept, waived = run(make_config())
        self.assertEqual(["blocking_in_seq"] * 2, [violation.rule for violation in waived])

    def test_severity_off_drops_the_rule(self):
        config = make_config()
        config.severities["blocking_in_seq"] = "off"
        kept, waived = run(config)
        self.assertNotIn("blocking_in_seq", {violation.rule for violation in [*kept, *waived]})

    def test_config_waiver_needs_matching_message(self):
        hit = rvt_lint.FileWaiver(rule="width-trunc", file="testdata/rules.sv", reason="test", match="from 8 to 4")
        miss = rvt_lint.FileWaiver(rule="width-trunc", file="testdata/rules.sv", reason="test", match="from 9 to 4")
        kept, _waived = run(make_config(waivers=[hit, miss]))
        self.assertNotIn("width-trunc", {violation.rule for violation in kept})
        self.assertEqual((1, 0), (hit.hits, miss.hits))

    def test_config_waiver_can_name_the_declaring_macro(self):
        hit = rvt_lint.FileWaiver(rule="unused-variable", file="testdata/rules.sv", reason="test", macro="DECLARE_SPARE")
        miss = rvt_lint.FileWaiver(rule="unused-variable", file="testdata/rules.sv", reason="test", macro="OTHER_MACRO")
        kept, _waived = run(make_config(waivers=[hit, miss]))
        self.assertNotIn("unused-variable", {violation.rule for violation in kept})
        self.assertEqual((1, 0), (hit.hits, miss.hits))

    def test_intentionally_unused_pattern_is_configurable(self):
        kept, _waived = run(make_config(intentionally_unused=""))
        self.assertIn("unused_sink", " ".join(violation.message for violation in kept))

    def test_suppressed_path_reports_nothing(self):
        kept, waived = run(make_config(suppress_paths=["testdata/"]))
        self.assertEqual(([], []), (kept, waived))

    def test_repo_config_loads_and_gates_by_default(self):
        config = rvt_lint.load_config(Path(__file__).parent / "rvt_lint.json")
        self.assertEqual("error", config.severity("width-trunc"))
        self.assertEqual("off", config.severity("empty-output-connection"))


if __name__ == "__main__":
    unittest.main()
