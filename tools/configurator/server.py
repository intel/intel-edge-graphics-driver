#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation

"""Local HTML5 configurator for customer-specific IEGD source bundles."""

from __future__ import annotations

import argparse
import json
import re
import shutil
import tarfile
import tempfile
from dataclasses import dataclass
from datetime import datetime, timezone
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Dict
from urllib.parse import urlparse


REPO_ROOT = Path(__file__).resolve().parents[2]
TOOL_ROOT = Path(__file__).resolve().parent
STATIC_ROOT = TOOL_ROOT / "static"
OUTPUT_ROOT = TOOL_ROOT / "output"


@dataclass(frozen=True)
class Component:
    key: str
    label: str
    description: str
    default: bool
    disabled_excludes: tuple[str, ...]
    removal_mode: str
    note: str


COMPONENTS: Dict[str, Component] = {
    "dp": Component(
        key="dp",
        label="DisplayPort / DP Alt-Mode",
        description="Includes AUX, link training, and native DisplayPort output support.",
        default=True,
        disabled_excludes=("hal/display/dp.c", "hal/display/dp.h"),
        removal_mode="physical-prune",
        note=(
            "Disabling DP removes the DisplayPort implementation files and bakes "
            "the generated bundle to build without DP support."
        ),
    ),
    "hdmi": Component(
        key="hdmi",
        label="HDMI",
        description="Includes HDMI bring-up and keeps HDMI selected as the default output protocol.",
        default=True,
        disabled_excludes=("hal/display/hdmi.c", "hal/display/hdmi.h"),
        removal_mode="physical-prune",
        note=(
            "Disabling HDMI removes the extracted HDMI implementation file and bakes "
            "the generated bundle to build without HDMI support."
        ),
    ),
}

SKIP_DIR_NAMES = {".git", ".idea", ".vscode", "__pycache__", "obj"}
SKIP_FILE_NAMES = {"iegd.ko", "iegd.mod", "modules.order", "Module.symvers", ".module-common.o"}
SKIP_SUFFIXES = {".o", ".ko", ".mod", ".cmd", ".pyc"}


def list_components() -> list[dict[str, object]]:
    return [
        {
            "key": component.key,
            "label": component.label,
            "description": component.description,
            "default": component.default,
            "removalMode": component.removal_mode,
            "note": component.note,
        }
        for component in COMPONENTS.values()
    ]


def validate_selection(selection: dict[str, object]) -> dict[str, bool]:
    enabled: dict[str, bool] = {}

    for key, component in COMPONENTS.items():
        raw_value = selection.get(key, component.default)
        if not isinstance(raw_value, bool):
            raise ValueError(f"component '{key}' must be true or false")
        enabled[key] = raw_value

    if not any(enabled.values()):
        raise ValueError("At least one component must remain enabled")

    return enabled


def should_skip_path(path: Path) -> bool:
    rel_path = path.relative_to(REPO_ROOT)

    if rel_path.parts and rel_path.parts[0] in SKIP_DIR_NAMES:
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


def configure_makefile(makefile_path: Path, enabled: dict[str, bool]) -> None:
    contents = makefile_path.read_text(encoding="utf-8")

    contents, count = re.subn(
        r"\nIEGD_ENABLE_HDMI \?= 1\n"
        r"IEGD_ENABLE_DP \?= 1\n"
        r"(?P<extra_defaults>(?:IEGD_ENABLE_(?!HDMI|DP)[A-Z0-9_]+ \?= [01]\n)*)\n"
        r"ifeq \(\$\(IEGD_ENABLE_HDMI\)\$\(IEGD_ENABLE_DP\),00\)\n"
        r"\$\(error At least one of IEGD_ENABLE_HDMI or IEGD_ENABLE_DP must be 1\)\n"
        r"endif\n",
        "\n\\g<extra_defaults>\n",
        contents,
        count=1,
    )
    if count != 1:
        raise RuntimeError("Unable to locate protocol-selection defaults block in Makefile")

    contents, count = re.subn(
        r"\nifeq \(\$\(IEGD_ENABLE_DP\),0\)\n"
        r"HAL_SRCS := \$\(filter-out hal/display/dp\.c,\$\(HAL_SRCS\)\)\n"
        r"endif\n",
        "\n",
        contents,
        count=1,
    )
    if count != 1:
        raise RuntimeError("Unable to locate IEGD_ENABLE_DP source-filter block in Makefile")

    contents, count = re.subn(
        r"\nifeq \(\$\(IEGD_ENABLE_HDMI\),0\)\n"
        r"HAL_SRCS := \$\(filter-out hal/display/hdmi\.c,\$\(HAL_SRCS\)\)\n"
        r"endif\n",
        "\n",
        contents,
        count=1,
    )
    if count != 1:
        raise RuntimeError("Unable to locate IEGD_ENABLE_HDMI source-filter block in Makefile")

    if not enabled["hdmi"]:
        contents, count = re.subn(
            r"^(IAL_SRCS := .*?)$",
            r"\1\nHAL_SRCS := $(filter-out hal/display/hdmi.c,$(HAL_SRCS))",
            contents,
            count=1,
            flags=re.MULTILINE,
        )
        if count != 1:
            raise RuntimeError("Unable to bake HDMI source filtering into generated Makefile")

    if not enabled["dp"]:
        contents, count = re.subn(
            r"^(IAL_SRCS := .*?)$",
            r"\1\nHAL_SRCS := $(filter-out hal/display/dp.c,$(HAL_SRCS))",
            contents,
            count=1,
            flags=re.MULTILINE,
        )
        if count != 1:
            raise RuntimeError("Unable to bake DP source filtering into generated Makefile")

    replacements = {
        r"^ccflags-y \+= -DIEGD_ENABLE_HDMI=\$\(IEGD_ENABLE_HDMI\)$":
            f"ccflags-y += -DIEGD_ENABLE_HDMI={1 if enabled['hdmi'] else 0}",
        r"^ccflags-y \+= -DIEGD_ENABLE_DP=\$\(IEGD_ENABLE_DP\)$":
            f"ccflags-y += -DIEGD_ENABLE_DP={1 if enabled['dp'] else 0}",
    }
    for pattern, replacement in replacements.items():
        contents, count = re.subn(pattern, replacement, contents, count=1, flags=re.MULTILINE)
        if count != 1:
            raise RuntimeError(f"Unable to set generated Makefile constant: {replacement}")

    makefile_path.write_text(contents, encoding="utf-8")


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
        "Build configuration is already baked into this bundle.",
        "No additional protocol build flags are required.",
        "",
        "Notes:",
    ]

    for key, is_enabled in enabled.items():
        if not is_enabled:
            lines.append(f"  - {COMPONENTS[key].note}")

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
        configure_makefile(bundle_root / "Makefile", enabled)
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
            self._send_json({"components": list_components()})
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
