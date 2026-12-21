# SPDX-FileCopyrightText: 2026 Tenstorrent USA, Inc.
# SPDX-License-Identifier: Apache-2.0

"""rv_tester rules that slang does not diagnose itself.

A rule is a function ``rule(design, report)``. ``design`` carries the
elaborated compilation, the syntax trees and the source manager; ``report``
takes a source location and a message. Rules are registered with ``@rule``.
"""

import re

import pyslang

RULES = {}


def rule(rule_id, summary):
    def decorate(fn):
        RULES[rule_id] = (fn, summary)
        return fn

    return decorate


_SYMBOL = pyslang.ast.SymbolKind
_EXPRESSION = pyslang.ast.ExpressionKind
_STATEMENT = pyslang.ast.StatementKind
_PROCEDURE = pyslang.ast.ProceduralBlockKind
_TIMING = pyslang.ast.TimingControlKind
_EDGE = pyslang.ast.EdgeKind

_VALUE_PARAMETER = re.compile(r"^[A-Z][A-Z0-9_]*$|^[A-Z][A-Za-z0-9]*$")
_TYPE_PARAMETER = re.compile(r"^[A-Z][A-Z0-9_]*$|^[a-z][a-z0-9_]*_t$")
_PARAMETER_SYNTAX = frozenset(
    {pyslang.syntax.SyntaxKind.Declarator, pyslang.syntax.SyntaxKind.TypeAssignment}
)


def _skip_uninstantiated(block):
    # Uninstantiated generate branches are bound with parameters of an
    # instance that did not select them, so their types are not real.
    if block.isUninstantiated:
        return pyslang.ast.VisitAction.Skip
    return None


def _visit_design(design, handlers):
    table = {_SYMBOL.GenerateBlock: _skip_uninstantiated}
    table.update(handlers)
    design.compilation.getRoot().visit(lookup_table=table)


def _event_edges(timing):
    if timing is None:
        return []
    if timing.kind == _TIMING.SignalEvent:
        return [timing.edge]
    if timing.kind == _TIMING.EventList:
        return [edge for event in timing.events for edge in _event_edges(event)]
    return []


def _always_timing(block):
    body = block.body
    if body.kind == _STATEMENT.Timed:
        return body.timing
    return None


def _is_sequential(block):
    if block.procedureKind == _PROCEDURE.AlwaysFF:
        return True
    if block.procedureKind != _PROCEDURE.Always:
        return False
    edges = _event_edges(_always_timing(block))
    return bool(edges) and all(edge in (_EDGE.PosEdge, _EDGE.NegEdge) for edge in edges)


def _is_combinational(block):
    if block.procedureKind == _PROCEDURE.AlwaysComb:
        return True
    if block.procedureKind != _PROCEDURE.Always:
        return False
    timing = _always_timing(block)
    return timing is not None and timing.kind == _TIMING.ImplicitEvent


def _is_procedural_local(expression):
    symbol = expression.getSymbolReference()
    if symbol is None:
        return False
    scope = symbol.parentScope
    return scope is not None and scope.isProceduralContext


def _assignments(block, nonblocking):
    found = []

    def visit_assignment(expression):
        if expression.isNonBlocking == nonblocking:
            found.append(expression)

    block.body.visit(lookup_table={_EXPRESSION.Assignment: visit_assignment})
    return found


@rule("blocking_in_seq", "blocking assignment to a non-local variable in a clocked block")
def blocking_in_seq(design, report):
    def visit_block(block):
        if not _is_sequential(block):
            return
        for assignment in _assignments(block, nonblocking=False):
            # Block-local temporaries are read in the same evaluation and
            # cannot race with other processes.
            if _is_procedural_local(assignment.left):
                continue
            report(
                assignment.sourceRange.start,
                "blocking assignment in a clocked block; other processes sampling "
                "this variable on the same edge race with it",
            )

    _visit_design(design, {_SYMBOL.ProceduralBlock: visit_block})


@rule("nonblocking_in_comb", "nonblocking assignment in a combinational block")
def nonblocking_in_comb(design, report):
    def visit_block(block):
        if not _is_combinational(block):
            return
        for assignment in _assignments(block, nonblocking=True):
            report(
                assignment.sourceRange.start,
                "nonblocking assignment in a combinational block",
            )

    _visit_design(design, {_SYMBOL.ProceduralBlock: visit_block})


@rule("logical_not_multibit", "logical NOT (!) applied to a multi-bit operand")
def logical_not_multibit(design, report):
    def visit_unary(expression):
        if expression.op != pyslang.ast.UnaryOperator.LogicalNot:
            return
        operand_type = expression.operand.type
        if operand_type.isIntegral and operand_type.bitWidth > 1:
            report(
                expression.sourceRange.start,
                f"logical NOT (!) on a {operand_type.bitWidth}-bit operand; "
                "compare against zero or use a reduction operator",
            )

    _visit_design(design, {_EXPRESSION.UnaryOp: visit_unary})


@rule("param_naming", "value parameters are ALL_CAPS or UpperCamelCase; type parameters are ALL_CAPS or end in _t")
def param_naming(design, report):
    def visit_parameter(parameter):
        # Each genvar loop iteration elaborates to a parameter named after the genvar.
        syntax = parameter.syntax
        if syntax is None or syntax.kind not in _PARAMETER_SYNTAX:
            return
        if parameter.kind == _SYMBOL.TypeParameter:
            if not _TYPE_PARAMETER.match(parameter.name):
                report(
                    parameter.location,
                    f"type parameter '{parameter.name}' is neither ALL_CAPS nor lower_case ending in _t",
                )
        elif not _VALUE_PARAMETER.match(parameter.name):
            report(
                parameter.location,
                f"parameter '{parameter.name}' is neither ALL_CAPS nor UpperCamelCase",
            )

    _visit_design(
        design,
        {
            _SYMBOL.Parameter: visit_parameter,
            _SYMBOL.TypeParameter: visit_parameter,
        },
    )


@rule("wildcard_port_conn", "instance connected with .*")
def wildcard_port_conn(design, report):
    wildcard = pyslang.syntax.SyntaxKind.WildcardPortConnection

    def visit_node(node):
        if node.kind == wildcard:
            report(
                node.getFirstToken().location,
                "wildcard port connection (.*) hides which signals are connected",
            )

    for tree in design.trees:
        tree.root.visit(visit_node)
