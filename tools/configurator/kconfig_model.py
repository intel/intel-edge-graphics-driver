# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation

"""Minimal Kconfig reader for the configurator.

Understands the subset of Kconfig the top-level Kconfig uses: `bool` symbols
with an optional prompt condition, `default`, `depends on`, `help`, and menus.
Anything else is rejected rather than silently ignored, so the configurator can
never disagree with what `make menuconfig` would do.

Two extensions are read from comments, which Kconfig tools ignore:

    config IEGD_ENABLE_DP
        bool "DisplayPort"
        # iegd-prune: hal/display/dp.c hal/display/dp.h

lists the source files that are physically removed from a customer bundle when
the symbol is disabled, and

    config IEGD_ENABLE_TGL
        bool "Tiger Lake"
        # iegd-require-one-of: IEGD_ENABLE_PTL

says that at least one of this symbol and the one named must stay enabled.
Kconfig cannot express that for two independently selectable options, so the
Makefile rejects the configuration and the configurator enforces it.
"""

from __future__ import annotations

import re
from dataclasses import dataclass
from pathlib import Path
from typing import Dict, Optional

PRUNE_TAG = "# iegd-prune:"
REQUIRE_TAG = "# iegd-require-one-of:"

# Expression AST (JSON friendly, also evaluated by the page):
#   ["sym", name] | ["const", bool] | ["not", e] | ["and", a, b] | ["or", a, b]
Expr = list

STRUCTURAL = {"config", "menu", "endmenu", "mainmenu"}

_UNSUPPORTED = {
    "select", "imply", "choice", "endchoice", "if", "endif", "source", "rsource",
    "range", "tristate", "int", "hex", "string", "visible", "comment", "menuconfig",
}


@dataclass(frozen=True)
class Symbol:
    name: str
    prompt: Optional[str]
    # Prompt visibility condition ("bool "x" if COND"); None when unconditional.
    prompt_if: Optional[Expr]
    default: bool
    depends: Optional[Expr]
    help: tuple[str, ...]
    prune: tuple[str, ...]
    # Symbol of which, together with this one, at least one must stay enabled.
    require_one_of: tuple[str, ...] = ()


def _tokenize(text: str) -> list[str]:
    tokens = re.findall(r"&&|\|\||[()!]|[A-Za-z0-9_]+", text)
    if "".join(tokens) != re.sub(r"\s+", "", text):
        raise ValueError(f"unsupported Kconfig expression: {text!r}")
    return tokens


def parse_expr(text: str) -> Expr:
    tokens = _tokenize(text)
    pos = 0

    def peek() -> Optional[str]:
        return tokens[pos] if pos < len(tokens) else None

    def take() -> str:
        nonlocal pos
        if pos >= len(tokens):
            raise ValueError(f"truncated Kconfig expression: {text!r}")
        pos += 1
        return tokens[pos - 1]

    def parse_or() -> Expr:
        node = parse_and()
        while peek() == "||":
            take()
            node = ["or", node, parse_and()]
        return node

    def parse_and() -> Expr:
        node = parse_not()
        while peek() == "&&":
            take()
            node = ["and", node, parse_not()]
        return node

    def parse_not() -> Expr:
        if peek() == "!":
            take()
            return ["not", parse_not()]
        if peek() == "(":
            take()
            node = parse_or()
            if take() != ")":
                raise ValueError(f"unbalanced parentheses in {text!r}")
            return node
        token = take()
        if token in ("y", "n"):
            return ["const", token == "y"]
        if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", token):
            raise ValueError(f"unexpected token {token!r} in {text!r}")
        return ["sym", token]

    node = parse_or()
    if pos != len(tokens):
        raise ValueError(f"trailing tokens in Kconfig expression: {text!r}")
    return node


def eval_expr(expr: Expr, values: Dict[str, bool]) -> bool:
    op = expr[0]
    if op == "const":
        return expr[1]
    if op == "sym":
        return values[expr[1]]
    if op == "not":
        return not eval_expr(expr[1], values)
    if op == "and":
        return eval_expr(expr[1], values) and eval_expr(expr[2], values)
    return eval_expr(expr[1], values) or eval_expr(expr[2], values)


def expr_symbols(expr: Optional[Expr]) -> set[str]:
    if expr is None:
        return set()
    if expr[0] == "sym":
        return {expr[1]}
    if expr[0] == "const":
        return set()
    return set().union(*(expr_symbols(sub) for sub in expr[1:]))


def _split_if(text: str) -> tuple[str, Optional[Expr]]:
    match = re.match(r"^(.*?)\s+if\s+(.+)$", text)
    if not match:
        return text, None
    return match.group(1), parse_expr(match.group(2))


def _and(a: Optional[Expr], b: Expr) -> Expr:
    return b if a is None else ["and", a, b]


def parse_kconfig(path: Path) -> list[Symbol]:
    """Return the symbols declared in *path*, in file order."""
    symbols: list[Symbol] = []
    cur: Optional[dict] = None
    in_help = False
    help_indent = 0
    help_first = True  # next nonblank help line sets the block's indentation
    menu_depth = 0

    def finish() -> None:
        nonlocal cur
        if cur is not None:
            symbols.append(Symbol(
                name=cur["name"], prompt=cur["prompt"], prompt_if=cur["prompt_if"],
                default=cur["default"], depends=cur["depends"],
                help=tuple(cur["help"]), prune=tuple(cur["prune"]),
                require_one_of=tuple(cur["require"]),
            ))
        cur = None

    for lineno, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        where = f"{path}:{lineno}"
        stripped = raw.strip()
        # Kconfig tabs stop at multiples of 8 columns; measure columns, not characters.
        expanded = raw.expandtabs(8)
        indent = len(expanded) - len(expanded.lstrip())

        if in_help:
            if not stripped:
                cur["help"].append("")
                continue
            if indent >= help_indent:
                if help_first:
                    # The block ends at the first line indented less than its first text.
                    help_indent = indent
                    help_first = False
                cur["help"].append(stripped)
                continue
            in_help = False

        if not stripped:
            continue

        if stripped.startswith("#"):
            if cur is not None and indent > 0 and stripped.startswith(PRUNE_TAG):
                cur["prune"].extend(stripped[len(PRUNE_TAG):].split())
            elif cur is not None and indent > 0 and stripped.startswith(REQUIRE_TAG):
                cur["require"].extend(stripped[len(REQUIRE_TAG):].split())
            continue

        keyword = stripped.split()[0]
        if keyword in _UNSUPPORTED:
            raise ValueError(f"{where}: unsupported Kconfig construct '{keyword}'")

        # Structural keywords are recognized regardless of indentation (outside help).
        if keyword in STRUCTURAL:
            finish()
            if keyword == "config":
                cur = {"name": stripped.split()[1], "prompt": None, "prompt_if": None,
                       "default": False, "default_seen": False, "depends": None, "help": [], "prune": [], "require": []}
            elif keyword == "menu":
                menu_depth += 1
            elif keyword == "endmenu":
                menu_depth -= 1
            continue

        if cur is None:
            raise ValueError(f"{where}: '{keyword}' outside a config block (menu attributes "
                             "are not supported)")

        rest = stripped[len(keyword):].strip()
        if keyword == "bool":
            if rest:
                # Parse the quoted label first so an "if" inside it is not a condition.
                match = re.fullmatch(r'"([^"]*)"(?:\s+if\s+(.+))?', rest)
                if not match:
                    raise ValueError(f"{where}: malformed prompt {rest!r}")
                cur["prompt"] = match.group(1)
                cur["prompt_if"] = parse_expr(match.group(2)) if match.group(2) else None
        elif keyword == "default":
            value, cond = _split_if(rest)
            if cond is not None or value not in ("y", "n"):
                raise ValueError(f"{where}: only unconditional 'default y|n' is supported")
            # Kconfig uses the first applicable default; later ones are only validated.
            if not cur["default_seen"]:
                cur["default"] = value == "y"
                cur["default_seen"] = True
        elif keyword == "depends":
            if not rest.startswith("on "):
                raise ValueError(f"{where}: malformed 'depends on'")
            cur["depends"] = _and(cur["depends"], parse_expr(rest[3:]))
        elif keyword in ("help", "---help---"):
            in_help = True
            help_indent = indent + 1
            help_first = True
        else:
            raise ValueError(f"{where}: unsupported Kconfig attribute '{keyword}'")

    finish()
    if menu_depth != 0:
        raise ValueError(f"{path}: unbalanced menu/endmenu")
    return symbols


class KconfigModel:
    """Symbols plus the semantics the configurator needs: validity and values."""

    def __init__(self, symbols: list[Symbol]):
        self.symbols = symbols
        self.by_name = {s.name: s for s in symbols}
        # Kconfig merges repeated declarations; that is not supported here.
        if len(self.by_name) != len(symbols):
            seen: set[str] = set()
            for sym in symbols:
                if sym.name in seen:
                    raise ValueError(f"duplicate Kconfig symbol {sym.name}")
                seen.add(sym.name)
        for sym in symbols:
            for ref in expr_symbols(sym.depends) | expr_symbols(sym.prompt_if):
                if ref not in self.by_name:
                    raise ValueError(f"{sym.name} references undefined symbol {ref}")
            for ref in sym.require_one_of:
                if sym.prompt is None or ref not in self.by_name or self.by_name[ref].prompt is None:
                    raise ValueError(f"{sym.name}: iegd-require-one-of needs two selectable symbols, got {ref}")
        self._check_acyclic()

    @classmethod
    def load(cls, path: Path) -> "KconfigModel":
        return cls(parse_kconfig(path))

    @property
    def selectable(self) -> list[Symbol]:
        """Symbols with a prompt, i.e. the ones a user can choose."""
        return [s for s in self.symbols if s.prompt is not None]

    def _check_acyclic(self) -> None:
        state: Dict[str, int] = {}

        def visit(name: str) -> None:
            if state.get(name) == 2:
                return
            if state.get(name) == 1:
                raise ValueError(f"circular Kconfig dependency involving {name}")
            state[name] = 1
            sym = self.by_name[name]
            for ref in expr_symbols(sym.depends) | expr_symbols(sym.prompt_if):
                visit(ref)
            state[name] = 2

        for sym in self.symbols:
            visit(sym.name)

    def resolve(self, selection: Dict[str, bool]) -> Dict[str, bool]:
        """Final value of every symbol given the user's choices (by symbol name).

        A symbol whose prompt is hidden or that has no prompt keeps its default;
        a symbol whose dependencies are not met is off.
        """
        values: Dict[str, bool] = {}

        def value(name: str) -> bool:
            if name in values:
                return values[name]
            sym = self.by_name[name]
            visible = sym.prompt is not None and (
                sym.prompt_if is None or eval_expr(sym.prompt_if, _Lazy(value)))
            result = selection.get(name, sym.default) if visible else sym.default
            if sym.depends is not None and not eval_expr(sym.depends, _Lazy(value)):
                result = False
            values[name] = result
            return result

        for sym in self.symbols:
            value(sym.name)
        return {sym.name: values[sym.name] for sym in self.symbols}

    def required_pairs(self) -> list[tuple[str, str]]:
        """(S, T) pairs where `bool "x" if T` implies at least one of S, T must be on.

        S is only selectable while T is on, so with T off S is forced to its
        default (y); with S off, T has to stay on.  Together that is S || T.
        That only holds when nothing else can force S off, so a symbol with
        `depends on` yields no pair.

        A symbol annotated `# iegd-require-one-of: T` also yields (S, T); both
        stay independently selectable and the rule is enforced outside Kconfig.
        """
        pairs = []
        for sym in self.selectable:
            cond = sym.prompt_if
            # A promptless T is not a component the user can turn off.
            if (cond is not None and cond[0] == "sym" and sym.default
                    and sym.depends is None
                    and self.by_name[cond[1]].prompt is not None):
                pairs.append((sym.name, cond[1]))
            pairs.extend((sym.name, other) for other in sym.require_one_of)
        return pairs

    def required_on(self, name: str) -> set[str]:
        """Symbols that must be on for *name* to be on (its `depends on`, transitively).

        Raises ValueError when a dependency is not a plain conjunction (`||`, `!`),
        since no single set of symbols then guarantees *name*.
        """
        result: set[str] = set()

        def walk(expr: Optional[Expr]) -> None:
            if expr is None or expr[0] == "const":
                return
            if expr[0] == "sym":
                if expr[1] not in result:
                    result.add(expr[1])
                    walk(self.by_name[expr[1]].depends)
            elif expr[0] == "and":
                walk(expr[1])
                walk(expr[2])
            else:
                raise ValueError(f"{name}: dependency {expr!r} cannot be pinned on")

        walk(self.by_name[name].depends)
        return result

    def dependents(self, name: str) -> set[str]:
        """Symbols forced off when *name* is off (transitive `depends on`, no negation)."""
        result: set[str] = set()
        changed = True
        while changed:
            changed = False
            for sym in self.symbols:
                if sym.name in result or sym.depends is None:
                    continue
                if _requires(sym.depends, {name} | result):
                    result.add(sym.name)
                    changed = True
        return result

    def prune_files(self, name: str) -> list[str]:
        """Files removed when *name* is disabled: its own plus those of its dependents."""
        files: list[str] = []
        for sym_name in [name, *sorted(self.dependents(name))]:
            for rel in self.by_name[sym_name].prune:
                if rel not in files:
                    files.append(rel)
        return files


class _Lazy(dict):
    """Mapping view that resolves symbols on demand for eval_expr."""

    def __init__(self, resolver):
        super().__init__()
        self._resolver = resolver

    def __getitem__(self, name):
        return self._resolver(name)


def _requires(expr: Expr, off: set[str]) -> bool:
    """True if *expr* is necessarily false whenever every symbol in *off* is false."""
    op = expr[0]
    if op == "sym":
        return expr[1] in off
    if op == "and":
        return _requires(expr[1], off) or _requires(expr[2], off)
    if op == "or":
        return _requires(expr[1], off) and _requires(expr[2], off)
    return False
