#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation

"""Local HTML5 configurator for customer-specific IEGD source bundles."""

from __future__ import annotations

import argparse
import json
import shutil
import tarfile
import tempfile
import threading
from dataclasses import dataclass
from datetime import datetime, timezone
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Dict, Optional
from urllib.parse import urlparse

from kconfig_model import REQUIRE_TAG, STRUCTURAL, KconfigModel


REPO_ROOT = Path(__file__).resolve().parents[2]
TOOL_ROOT = Path(__file__).resolve().parent
STATIC_ROOT = TOOL_ROOT / "static"
OUTPUT_ROOT = TOOL_ROOT / "output"


KCONFIG_PATH = REPO_ROOT / "Kconfig"
SYMBOL_PREFIX = "IEGD_ENABLE_"


@dataclass(frozen=True)
class Component:
    """One user-selectable Kconfig option, as shown on the configurator page."""

    key: str
    label: str
    description: str
    default: bool
    # Files physically pruned when the component is disabled: those listed by its
    # "# iegd-prune:" annotation plus those of the options that depend on it.
    disabled_excludes: tuple[str, ...]
    removal_mode: str
    # Help paragraphs after the first, shown below the description.
    note: str
    # Kconfig symbol gating this component.  When the component is excluded its
    # sources are physically pruned, so this symbol is also made unselectable in
    # the bundle's Kconfig (see constrain_kconfig).
    kconfig_symbol: str
    # "depends on" expression over component keys (see kconfig_model.Expr).
    depends_on: Optional[list] = None
    # Prompt condition ("bool "x" if COND") over component keys.  While false the
    # option is hidden and takes its default.
    prompt_if: Optional[list] = None


def component_key(symbol: str) -> str:
    if symbol.startswith(SYMBOL_PREFIX):
        symbol = symbol[len(SYMBOL_PREFIX):]
    return symbol.lower()


def load_components(model: KconfigModel) -> Dict[str, Component]:
    """Build the component table from the Kconfig; every prompted symbol is one."""

    def keyed(expr: Optional[list]) -> Optional[list]:
        # Components are addressed by key.  A promptless symbol is its default
        # gated by its own dependencies, so expand it in place.
        if expr is None:
            return None
        if expr[0] == "sym":
            sym = model.by_name[expr[1]]
            if sym.prompt:
                return ["sym", component_key(sym.name)]
            default = ["const", sym.default]
            return default if sym.depends is None else ["and", default, keyed(sym.depends)]
        if expr[0] == "const":
            return expr
        return [expr[0], *(keyed(sub) for sub in expr[1:])]

    components: Dict[str, Component] = {}
    for sym in model.selectable:
        paragraphs = _paragraphs(sym.help)
        files = tuple(model.prune_files(sym.name))
        key = component_key(sym.name)
        if key in components:
            raise ValueError(f"{sym.name}: duplicate component key '{key}'")
        components[key] = Component(
            key=key,
            label=sym.prompt,
            description=paragraphs[0] if paragraphs else sym.prompt,
            default=sym.default,
            disabled_excludes=files,
            removal_mode="physical-prune" if files else "build-gated",
            note=" ".join(paragraphs[1:]),
            kconfig_symbol=sym.name,
            depends_on=keyed(sym.depends),
            prompt_if=keyed(sym.prompt_if),
        )
    return components


def _paragraphs(help_lines: tuple[str, ...]) -> list[str]:
    paragraphs, current = [], []
    for line in (*help_lines, ""):
        if line:
            current.append(line)
        elif current:
            paragraphs.append(" ".join(current))
            current = []
    return paragraphs


# Rebuilt from the Kconfig on every API request (see refresh_components), so
# adding or editing an option needs no change to this file and no restart.
MODEL: KconfigModel
COMPONENTS: Dict[str, Component]


# The server is threaded and MODEL/COMPONENTS are swapped on reload, so a request
# holds this lock from its reload until it has finished using them.
STATE_LOCK = threading.RLock()


def refresh_components() -> None:
    global MODEL, COMPONENTS
    model = KconfigModel.load(KCONFIG_PATH)
    components = load_components(model)
    with STATE_LOCK:
        MODEL, COMPONENTS = model, components


refresh_components()

SKIP_DIR_NAMES = {".git", ".idea", ".vscode", "__pycache__", "obj"}
SKIP_FILE_NAMES = {"iegd.ko", "iegd.mod", "modules.order", "Module.symvers", ".module-common.o"}
SKIP_SUFFIXES = {".o", ".ko", ".mod", ".cmd", ".pyc"}


def count_code_lines(text: str) -> int:
    """Count C source lines that hold code, like cloc: no blanks, no comment-only lines."""
    count = 0
    in_block = False
    in_string = ""  # persists across lines only for a backslash-continued literal
    for line in text.splitlines():
        has_code = False
        i = 0
        continued = False
        while i < len(line):
            two = line[i : i + 2]
            ch = line[i]
            if in_block:
                if two == "*/":
                    in_block = False
                    i += 2
                    continue
            elif in_string:
                has_code = True
                if ch == "\\":
                    continued = i + 1 >= len(line)
                    i += 1
                elif ch == in_string:
                    in_string = ""
            elif two == "/*":
                in_block = True
                i += 2
                continue
            elif two == "//":
                break
            elif ch in "\"'":
                in_string = ch
                has_code = True
            elif not ch.isspace():
                has_code = True
            i += 1
        if not continued:
            in_string = ""
        if has_code:
            count += 1
    return count


def count_lines_saved(component: Component) -> int:
    """Lines of code removed from the bundle when the component is disabled.

    Counts code lines (blanks and comments excluded, as cloc does) in the
    physically pruned files only; code in remaining files that is guarded by the
    component's IEGD_ENABLE_* macro is still shipped (compiled out), so it is
    not included.
    """
    total = 0
    for rel_path in component.disabled_excludes:
        path = REPO_ROOT / rel_path
        if path.is_file():
            total += count_code_lines(path.read_text(encoding="utf-8", errors="replace"))
    return total


def list_components() -> dict[str, object]:
    return {
        "components": [
            {
                "key": component.key,
                "label": component.label,
                "description": component.description,
                "default": component.default,
                "removalMode": component.removal_mode,
                "note": component.note,
                "linesSaved": count_lines_saved(component),
                "dependsOn": component.depends_on,
                "promptIf": component.prompt_if,
            }
            for component in COMPONENTS.values()
        ],
        # Pairs of component keys of which at least one must stay enabled.
        "requiredOneOf": [
            [component_key(a), component_key(b)] for a, b in MODEL.required_pairs()
        ],
    }


def validate_selection(selection: dict[str, object]) -> dict[str, bool]:
    """Check the user's choices and return the effective state of every component.

    A component whose dependencies are not met is reported as disabled, as
    Kconfig would.
    """
    chosen: dict[str, bool] = {}

    for key, component in COMPONENTS.items():
        raw_value = selection.get(key, component.default)
        if not isinstance(raw_value, bool):
            raise ValueError(f"component '{key}' must be true or false")
        chosen[key] = raw_value

    if not any(chosen.values()):
        raise ValueError("At least one component must remain enabled")

    def require_pairs(is_on) -> None:
        for first, second in MODEL.required_pairs():
            if not is_on(first) and not is_on(second):
                raise ValueError(
                    f"At least one of {COMPONENTS[component_key(first)].label} or "
                    f"{COMPONENTS[component_key(second)].label} must remain enabled"
                )

    # The choices as made, then as resolved: a member whose dependency is off is
    # forced off, which can leave both members of a pair off.
    require_pairs(lambda symbol: chosen[component_key(symbol)])
    values = MODEL.resolve({c.kconfig_symbol: chosen[c.key] for c in COMPONENTS.values()})
    require_pairs(lambda symbol: values[symbol])
    return {key: values[component.kconfig_symbol] for key, component in COMPONENTS.items()}


def should_skip_path(path: Path) -> bool:
    rel_path = path.relative_to(REPO_ROOT)

    if any(part in SKIP_DIR_NAMES for part in rel_path.parts[:-1]):
        return True

    if rel_path.parts[:3] == ("tools", "configurator", "output"):
        return True

    if path.is_dir():
        return path.name in SKIP_DIR_NAMES

    if path.name in SKIP_FILE_NAMES:
        return True

    if path.suffix in SKIP_SUFFIXES:
        return True

    return False


def copy_repo_tree(destination_root: Path, disabled_paths: set[Path]) -> None:
    for src_path in REPO_ROOT.rglob("*"):
        if should_skip_path(src_path):
            continue

        rel_path = src_path.relative_to(REPO_ROOT)
        if rel_path in disabled_paths:
            continue

        dst_path = destination_root / rel_path
        if src_path.is_dir():
            dst_path.mkdir(parents=True, exist_ok=True)
            continue

        dst_path.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src_path, dst_path)


def _make_promptless(lines: list[str], symbol: str, value: bool, reason: str) -> None:
    """Strip the prompt from 'config <symbol>' and pin its default to <value>."""
    start = next((i for i, line in enumerate(lines) if line.strip() == f"config {symbol}"), None)
    if start is None:
        raise RuntimeError(f"Unable to locate 'config {symbol}' in the bundle Kconfig")

    # The block runs to the next structural keyword at any indentation, skipping
    # help text (which may legitimately start with such a word).
    end = len(lines)
    help_indent = None  # None outside help; else minimum indent of help text
    help_first = False
    for i in range(start + 1, len(lines)):
        stripped = lines[i].strip()
        if not stripped:
            continue
        expanded = lines[i].expandtabs(8)
        indent = len(expanded) - len(expanded.lstrip())
        if help_indent is not None:
            if indent >= help_indent:
                if help_first:
                    help_indent = indent
                    help_first = False
                continue
            help_indent = None
        keyword = stripped.split()[0]
        if keyword in STRUCTURAL:
            end = i
            break
        if keyword in ("help", "---help---"):
            help_indent = indent + 1
            help_first = True

    block = lines[start:end]
    default_line = f"default {'y' if value else 'n'}"
    prompt_at = None
    default_seen = False
    rewritten = []
    for line in block:
        stripped = line.strip()
        indent = line[: len(line) - len(line.lstrip())]
        if stripped.startswith("bool "):
            # Drops any "if <cond>" on the prompt along with the prompt itself.
            rewritten.append(f"{indent}bool")
            prompt_at = len(rewritten)
        elif stripped.startswith("default "):
            rewritten.append(f"{indent}{default_line}")
            default_seen = True
        elif stripped.startswith(REQUIRE_TAG):
            # The symbol is no longer selectable, so the rule is settled and the
            # bundle's configurator would reject an annotation on a promptless one.
            continue
        else:
            rewritten.append(line)
    if prompt_at is None:
        raise RuntimeError(f"'config {symbol}' has no bool prompt to remove")
    if not default_seen:
        # No explicit default means n; pin the value we need.
        bool_line = rewritten[prompt_at - 1]
        indent = bool_line[: len(bool_line) - len(bool_line.lstrip())]
        rewritten.insert(prompt_at, f"{indent}{default_line}")

    rewritten.insert(1, reason)
    lines[start:end] = rewritten


def _drop_satisfied_requires(lines: list[str], symbols: set[str]) -> list[str]:
    """Remove *symbols* from the "# iegd-require-one-of:" lines of every block.

    A symbol that was made promptless is pinned on, or pruned with its partner
    pinned on, so a rule naming it is settled.  The bundle's configurator rejects
    a rule that names a promptless symbol, so drop it; rules between symbols that
    are still selectable are kept.
    """
    result = []
    for line in lines:
        stripped = line.strip()
        if stripped.startswith(REQUIRE_TAG):
            names = [name for name in stripped[len(REQUIRE_TAG):].split() if name not in symbols]
            if not names:
                continue
            line = f"{line[: len(line) - len(line.lstrip())]}{REQUIRE_TAG} {' '.join(names)}"
        result.append(line)
    return result


def constrain_kconfig(bundle_root: Path, enabled: dict[str, bool]) -> None:
    """Make excluded components unselectable in the bundle's Kconfig.

    The bundle physically prunes the sources of every excluded component, so a
    customer who re-enables one through `make menuconfig` (or allyesconfig)
    would set -DIEGD_ENABLE_<X>=1 against files that are not in the tree and get
    a broken build.  Strip the prompt from each excluded symbol and force it to
    n: a promptless symbol cannot be selected interactively and is not touched
    by allyesconfig, so the configuration can never contradict the tree.

    Components that remove no files stay selectable; their choice is only the
    default captured in .config.  Every pruned component is pinned off, even if
    an unmet dependency already hides it: that dependency may be satisfiable
    in the bundle (e.g. `depends on A || B`) while the sources are gone.

    Where the Kconfig requires at least one of two options (a prompt that is
    only shown `if` the other is enabled, e.g. HDMI if DP), the one that remains
    when the other is excluded is mandatory, so make it promptless and forced on
    as well; otherwise allnoconfig or menuconfig could switch off the last
    remaining option.
    """
    kconfig_path = bundle_root / "Kconfig"
    lines = kconfig_path.read_text(encoding="utf-8").splitlines()

    promptless: set[str] = set()
    for key, is_enabled in enabled.items():
        component = COMPONENTS[key]
        if is_enabled or not component.disabled_excludes:
            continue
        promptless.add(component.kconfig_symbol)
        _make_promptless(
            lines,
            component.kconfig_symbol,
            False,
            "\t# Excluded from this bundle: the implementation files were removed,\n"
            "\t# so this option is not selectable and is forced off.",
        )

    # Several pairs can share a surviving symbol; rewrite each one once.
    forced_on: list[str] = []
    for first, second in MODEL.required_pairs():
        remaining = [sym for sym in (first, second) if enabled[component_key(sym)]]
        if len(remaining) != 1:
            continue
        # A build-gated counterpart stays selectable, so the survivor can still be
        # turned off by re-enabling it; only a pruned (pinned-off) one forces this.
        disabled = first if remaining[0] == second else second
        if not COMPONENTS[component_key(disabled)].disabled_excludes:
            continue
        # The survivor only stays on while its prerequisites do, so pin those on too.
        survivor = remaining[0]
        try:
            needed = MODEL.required_on(survivor)
        except ValueError as error:
            raise ValueError(
                f"{COMPONENTS[component_key(survivor)].label} must stay enabled but "
                f"cannot be guaranteed in the bundle: {error}"
            ) from error
        for symbol in [survivor, *sorted(needed)]:
            # Promptless prerequisites are not selectable already.
            if symbol not in forced_on and MODEL.by_name[symbol].prompt is not None:
                forced_on.append(symbol)

    for symbol in forced_on:
        promptless.add(symbol)
        _make_promptless(
            lines,
            symbol,
            True,
            "\t# The only one of its kind in this bundle: at least one is required,\n"
            "\t# so this option is not selectable and is forced on.",
        )

    lines = _drop_satisfied_requires(lines, promptless)
    kconfig_path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def configure_kconfig(bundle_root: Path, enabled: dict[str, bool]) -> None:
    values = MODEL.resolve({c.kconfig_symbol: enabled[c.key] for c in COMPONENTS.values()})
    lines = ["# Automatically generated by IEGD Configurator; DO NOT EDIT.", ""]
    for name, val in values.items():
        if val:
            lines.append(f"CONFIG_{name}=y")
        else:
            lines.append(f"# CONFIG_{name} is not set")
    config_text = "\n".join(lines) + "\n"
    (bundle_root / ".config").write_text(config_text, encoding="utf-8")
    (bundle_root / "defconfig").write_text(config_text, encoding="utf-8")


def write_bundle_manifest(bundle_root: Path, enabled: dict[str, bool]) -> None:
    selected = [COMPONENTS[key].label for key, is_enabled in enabled.items() if is_enabled]
    excluded = [COMPONENTS[key].label for key, is_enabled in enabled.items() if not is_enabled]
    generated_at = datetime.now(timezone.utc).strftime("%Y-%m-%d %H:%M:%SZ")

    lines = [
        "Intel Edge Graphics Driver Customer Bundle",
        "",
        f"Generated: {generated_at}",
        f"Selected components: {', '.join(selected)}",
        f"Excluded components: {', '.join(excluded) if excluded else 'None'}",
        "",
        "Build configuration is captured in the generated .config and",
        "defconfig; no additional protocol build flags are required.",
        "Run 'make menuconfig' to adjust it. Excluded components cannot be",
        "re-enabled there: their sources are not part of this bundle, so their",
        "Kconfig options are forced off.",
        "",
        "Notes:",
    ]

    for key, is_enabled in enabled.items():
        if is_enabled:
            continue
        if COMPONENTS[key].disabled_excludes:
            lines.append(
                f"  - {COMPONENTS[key].label}: its implementation files were removed and "
                "the generated configuration builds without it."
            )
        else:
            lines.append(
                f"  - {COMPONENTS[key].label}: disabled in the generated configuration only; "
                "no source files were removed."
            )

    lines.extend(
        [
            "",
            "Build:",
            "  make -j<num_threads>",
            "",
        ]
    )

    (bundle_root / "CUSTOMER_BUNDLE.md").write_text("\n".join(lines), encoding="utf-8")
    (bundle_root / "tools" / "configurator").mkdir(parents=True, exist_ok=True)
    (bundle_root / "tools" / "configurator" / "selection.json").write_text(
        json.dumps(
            {
                "generatedAt": generated_at,
                "components": enabled,
            },
            indent=2,
        )
        + "\n",
        encoding="utf-8",
    )


def create_bundle(enabled: dict[str, bool]) -> Path:
    disabled_paths = {
        Path(component_path)
        for key, component in COMPONENTS.items()
        if not enabled[key]
        for component_path in component.disabled_excludes
    }
    OUTPUT_ROOT.mkdir(parents=True, exist_ok=True)
    timestamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
    selected_slug = "-".join(key for key, is_enabled in enabled.items() if is_enabled)
    bundle_name = f"iegd-{selected_slug}-bundle-{timestamp}"
    archive_path = OUTPUT_ROOT / f"{bundle_name}.tar.gz"

    with tempfile.TemporaryDirectory(prefix="iegd-configurator-") as temp_dir:
        temp_root = Path(temp_dir)
        bundle_root = temp_root / bundle_name
        bundle_root.mkdir(parents=True, exist_ok=True)

        copy_repo_tree(bundle_root, disabled_paths)
        constrain_kconfig(bundle_root, enabled)
        configure_kconfig(bundle_root, enabled)
        write_bundle_manifest(bundle_root, enabled)

        with tarfile.open(archive_path, "w:gz") as tar_file:
            tar_file.add(bundle_root, arcname=bundle_name)

    return archive_path


class ConfiguratorHandler(BaseHTTPRequestHandler):
    server_version = "IEGDConfigurator/1.0"

    def _send_json(self, payload: dict[str, object], status: HTTPStatus = HTTPStatus.OK) -> None:
        body = (json.dumps(payload, indent=2) + "\n").encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _send_file(self, file_path: Path, content_type: str) -> None:
        body = file_path.read_bytes()
        self.send_response(HTTPStatus.OK)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self) -> None:
        parsed = urlparse(self.path)

        if parsed.path == "/api/components":
            try:
                with STATE_LOCK:
                    refresh_components()
                    payload = list_components()
                self._send_json(payload)
            except Exception as error:  # pragma: no cover
                self._send_json({"error": f"unable to read Kconfig: {error}"}, HTTPStatus.INTERNAL_SERVER_ERROR)
            return

        if parsed.path in {"/", "/index.html"}:
            self._send_file(STATIC_ROOT / "index.html", "text/html; charset=utf-8")
            return

        self._send_json({"error": "not found"}, HTTPStatus.NOT_FOUND)

    def do_POST(self) -> None:
        parsed = urlparse(self.path)

        if parsed.path != "/api/generate":
            self._send_json({"error": "not found"}, HTTPStatus.NOT_FOUND)
            return

        try:
            content_length = int(self.headers.get("Content-Length", "0"))
            request_body = self.rfile.read(content_length)
            payload = json.loads(request_body or b"{}")
            selection = payload.get("components", {})
            if not isinstance(selection, dict):
                raise ValueError("'components' must be an object")

            with STATE_LOCK:
                refresh_components()
                enabled = validate_selection(selection)
                archive_path = create_bundle(enabled)
            archive_bytes = archive_path.read_bytes()
        except ValueError as error:
            self._send_json({"error": str(error)}, HTTPStatus.BAD_REQUEST)
            return
        except Exception as error:  # pragma: no cover
            self._send_json({"error": f"bundle generation failed: {error}"}, HTTPStatus.INTERNAL_SERVER_ERROR)
            return

        self.send_response(HTTPStatus.OK)
        self.send_header("Content-Type", "application/gzip")
        self.send_header("Content-Length", str(len(archive_bytes)))
        self.send_header("Content-Disposition", f'attachment; filename="{archive_path.name}"')
        self.end_headers()
        self.wfile.write(archive_bytes)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Run the local IEGD customer bundle configurator")
    parser.add_argument("--host", default="127.0.0.1", help="Host interface to bind")
    parser.add_argument("--port", default=8000, type=int, help="TCP port to listen on")
    return parser.parse_args()


def main() -> None:
    args = parse_args()
    httpd = ThreadingHTTPServer((args.host, args.port), ConfiguratorHandler)
    print(f"IEGD configurator running at http://{args.host}:{args.port}")
    print("Press Ctrl+C to stop.")
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        httpd.server_close()


if __name__ == "__main__":
    main()
