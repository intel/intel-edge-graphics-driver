#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
"""
@file test_configurator.py
@brief End-to-end test harness for the IEGD bundle configurator (tools/configurator/server.py).

The configurator serves a local page that lets a customer pick which platforms
(PTL/WCL, TGL) and which display protocols (DP, HDMI) ship in a generated
source bundle.  A selection flows:

    selection  ->  POST /api/generate  ->  a .tar.gz bundle in which
                     * the disabled protocol's or platform's files are physically
                       pruned,
                     * a .config/defconfig selects the IEGD_ENABLE_* symbols
                       the Makefile turns into -DIEGD_ENABLE_<P>=<0|1>, and
                     * the driver code guarded by those flags behaves correctly.

"Does the bundle build" is necessary but NOT sufficient: the -DIEGD_ENABLE_*
flags drive real behavior in cmn/iegd_display_caps.h and are enforced by the
driver's INIT_DISPLAY ioctl (a proto disabled at build time is rejected with
-EOPNOTSUPP).  This harness therefore tests the whole chain, in layers:

  Prereq       — python3 + cc available; `python3 server.py` starts and serves.
  HttpApiTests — /api/components, 404s, 400 validation, downloads, stress; each
                    subtest runs its body under BOTH transports as sub-cases
                    (case a: server.py subprocess, case b: in-process handler)
                    and fails if either case fails.
  BundleTests  — file pruning, generated .config/defconfig, skip rules, manifest.
  BuildTests   — `make` each variant into a real .ko in a persisted work dir;
                    reason=BUILD_FAILED on failure.  Self-skips without kernel
                    headers (NO_KERNEL_HEADERS).
  FunctionalTests — compile+run a C probe against each bundle's caps header and
                    assert every flag-guarded function (incl. a resolution/mode
                    use-case) matches the declared selection.
  StaticAssertTests — the caps header must reject HDMI=0 && DP=0 at compile time.
  KernelInitTests   — DISRUPTIVE, needs root: per variant build the .ko ->
                    unload live driver -> insmod the VARIANT .ko from the work
                    dir -> run a pure-Python load-time proto gate matrix (reload
                    with proto=<target>, read /sys/module/iegd/parameters/proto)
                    + the ORIGINAL build/bin IGT binaries (display_initialization
                    bring-up/sweeps/flip + page_flip 07) ->
                    always restore the original driver (addCleanup, runs even on
                    failure).  Asserts THREE properties; any one of them fails the
                    variant:
                      1. the build flag gates the protocol:
                         * disabled proto -> clamped to the build default at load;
                                             no clamp on a pruned build is GATE_LEAK.
                         * enabled  proto -> NOT rejected as disabled;
                                             rejecting it is GATE_OVERBLOCK.
                      2. page_flip_api render-verifies on the variant.
                      3. display_initialization bring-up/sweeps/flip pass on the
                         variant.
                    For 2 and 3 a nested IGT exit outside (0, 77) is recorded as a
                    problem, so a bench fault (HDMI_DISPLAY_DOWN, MONITOR_NOT_CONNECTED,
                    FALSE_BRINGUP) surfaces as a KernelInit FAIL even when proto gating
                    passed — read the reason= token before suspecting the gate.
                    Also F7/F8: insmod proto=99 / proto=<disabled> must clamp
                    /sys/module/iegd/parameters/proto to the build default.
                    Self-skips as non-root (NOT_ROOT); the driver unload/reload
                    is the reason it runs only when privileged.

@par Subtest Inventory
Subtest methods use the `subtest_NN_*` prefix; the runner lists and runs them
as `<Class>.subtest_NN_*`.  Each of the 36 methods is exactly one entry — the
`##` column equals the subtest number.  The eleven HttpApiTests subtests (05-15)
each exercise both transports internally (case a: server.py subprocess, case b:
in-process handler) and fail if either case fails.
| ## | Pri | Subtest Function Name (binary@subtest form)               | Verifies                                              |
|----|-----|-----------------------------------------------------------|-------------------------------------------------------|
|  1 | P1  | PrereqTests.subtest_01_interpreter_version_supported      | Running interpreter (reused for the server) is >= 3.8 |
|  2 | P2  | PrereqTests.subtest_02_c_compiler_available               | cc/gcc on PATH (skips compile layers if absent)       |
|  3 | P1  | PrereqTests.subtest_03_server_module_api_surface          | server.py exposes create_bundle/validate_selection    |
|  4 | P1  | PrereqTests.subtest_04_make_configurator_serves           | `python3 server.py` starts and answers a GET          |
|  5 | P1  | HttpApiTests.subtest_05_components_listed                 | GET /api/components -> every Kconfig option, all default=True |
|  6 | P2  | HttpApiTests.subtest_06_index_served                      | GET / -> 200, actual HTML page (both transports)      |
|  7 | P2  | HttpApiTests.subtest_07_unknown_path_404                  | unknown path -> 404 + error JSON (both transports)    |
|  8 | P1  | HttpApiTests.subtest_08_hdmi_only_downloads               | POST hdmi-only -> valid gzip bundle (both transports) |
|  9 | P1  | HttpApiTests.subtest_09_dp_only_downloads                 | POST dp-only -> valid gzip bundle (both transports)   |
| 10 | P1  | HttpApiTests.subtest_10_both_downloads                    | POST both -> valid gzip bundle (both transports)      |
| 11 | P1  | HttpApiTests.subtest_11_exclude_both_rejected             | exclude-both selection -> HTTP 400 (both transports)  |
| 12 | P1  | HttpApiTests.subtest_12_non_bool_rejected                 | non-boolean selection -> HTTP 400 (both transports)   |
| 13 | P2  | HttpApiTests.subtest_13_repeated_regeneration             | repeated generate stays valid (both transports)       |
| 14 | P2  | HttpApiTests.subtest_14_concurrent_downloads              | parallel generate integrity (both transports)         |
| 15 | P2  | HttpApiTests.subtest_15_server_restart                    | stop+restart each transport keeps serving             |
| 16 | P1  | BundleTests.subtest_16_dp_files_pruned_when_disabled      | dp.c/.h present iff DP enabled                        |
| 17 | P1  | BundleTests.subtest_17_hdmi_files_pruned_when_disabled    | hdmi.c present iff HDMI enabled                       |
| 18 | P1  | BundleTests.subtest_18_generated_config_symbols           | .config/defconfig symbols + deps per variant          |
| 19 | P2  | BundleTests.subtest_19_skip_rules                         | .git/obj/*.o/*.ko/output excluded from bundle         |
| 20 | P2  | BundleTests.subtest_20_selection_manifest                 | selection.json + CUSTOMER_BUNDLE.md match sel         |
| 21 | P1  | BuildTests.subtest_21_both_variant_builds                 | both-variant .ko builds (skips w/o headers)           |
| 22 | P1  | BuildTests.subtest_22_dp_only_variant_builds              | dp-only .ko builds (skips w/o headers)                |
| 23 | P1  | BuildTests.subtest_23_hdmi_only_variant_builds            | hdmi-only .ko builds (skips w/o headers)              |
| 24 | P1  | FunctionalTests.subtest_24_both_enabled_behavior          | caps header: HDMI+DP+USB-C all supported              |
| 25 | P1  | FunctionalTests.subtest_25_dp_only_behavior               | caps header: DP+USB-C only, default DP                |
| 26 | P1  | FunctionalTests.subtest_26_hdmi_only_behavior             | caps header: HDMI only, default HDMI                  |
| 27 | P1  | StaticAssertTests.subtest_27_both_off_fails_static_assert | HDMI=0 && DP=0 fails at compile time                  |
| 28 | P1  | KernelInitTests.subtest_28_both_variant_gating            | root: both-variant proto gate correct                 |
| 29 | P1  | KernelInitTests.subtest_29_dp_only_variant_gating         | root: dp-only proto gate (HDMI rejected)              |
| 30 | P1  | KernelInitTests.subtest_30_hdmi_only_variant_gating       | root: hdmi-only proto gate (DP rejected)              |
| 31 | P2  | KernelInitTests.subtest_31_clamp_out_of_range_both        | root F7: proto=99 clamps to default (both)            |
| 32 | P2  | KernelInitTests.subtest_32_clamp_out_of_range_dp_only     | root F7: proto=99 clamps to default (dp)              |
| 33 | P2  | KernelInitTests.subtest_33_clamp_out_of_range_hdmi_only   | root F7: proto=99 clamps to default (hdmi)            |
| 34 | P2  | KernelInitTests.subtest_34_clamp_disabled_proto_dp_only   | root F8: disabled proto=0 clamps to default           |
| 35 | P2  | KernelInitTests.subtest_35_clamp_disabled_proto_hdmi_only | root F8: disabled proto=1 clamps to default           |
| 36 | P1  | BundleTests.subtest_36_edid_files_pruned_when_disabled    | edid.c/info.c present iff EDID enabled                |
| 37 | P1  | BundleTests.subtest_37_render_files_pruned_when_disabled  | render implementation files absent in display-only bundle |
| 38 | P1  | BuildTests.subtest_38_display_only_variant_builds         | display-only bundle builds a real .ko                 |
| 39 | P1  | BundleTests.subtest_39_makefile_not_rewritten             | bundle Makefile unmodified; flags come from .config   |
| 40 | P1  | BundleTests.subtest_40_pruned_options_not_selectable      | pruned components cannot be re-enabled in Kconfig     |
| 41 | P1  | BundleTests.subtest_41_minimal_configs_buildable          | allnoconfig/all-off keep a protocol; no platform: make fails |
| 42 | P1  | KconfigDiscoveryTests.subtest_42_new_option_listed        | a new Kconfig option appears in the API, no .py edit  |
| 43 | P1  | KconfigDiscoveryTests.subtest_43_dependencies_enforced    | unmet `depends on` forces an option off in .config    |
| 44 | P1  | KconfigDiscoveryTests.subtest_44_prune_annotation_used    | `# iegd-prune:` files (and dependents') are pruned    |
| 45 | P2  | KconfigDiscoveryTests.subtest_45_unsupported_rejected     | unsupported Kconfig syntax is rejected, not ignored   |
| 46 | P2  | KconfigDiscoveryTests.subtest_46_string_continuation_counted | continued string literals keep line counts correct |
| 47 | P2  | KconfigDiscoveryTests.subtest_47_mixed_whitespace_indent  | tab/space indentation compared in columns             |
| 48 | P2  | KconfigDiscoveryTests.subtest_48_help_dedent_ends_block   | help ends when indentation drops below its first text |
| 49 | P2  | KconfigDiscoveryTests.subtest_49_survivor_prerequisites_pinned | required-pair survivor keeps its prerequisites on |
| 50 | P2  | KconfigDiscoveryTests.subtest_50_indented_config_in_menu  | indented config entries parse and bound rewrites      |
| 51 | P2  | KconfigDiscoveryTests.subtest_51_gated_counterpart_not_pinned | build-gated counterpart does not pin the survivor |
| 52 | P1  | BundleTests.subtest_52_ptl_files_pruned_when_disabled     | PTL/WCL files present iff PTL enabled                 |
| 53 | P1  | BundleTests.subtest_53_tgl_files_pruned_when_disabled     | TGL files present iff TGL enabled                     |
| 54 | P1  | BuildTests.subtest_54_tgl_only_variant_builds             | TGL-only bundle (PTL/WCL pruned) builds a real .ko    |
| 55 | P1  | BuildTests.subtest_55_ptl_only_variant_builds             | PTL-only bundle (TGL pruned) builds a real .ko        |
| 56 | P1  | HttpApiTests.subtest_56_exclude_all_platforms_rejected    | exclude-all-platforms selection -> HTTP 400 (both transports) |
| 57 | P1  | KconfigDiscoveryTests.subtest_57_require_one_of_annotation | `# iegd-require-one-of:` keeps both options selectable, needs one |
| 58 | P1  | BundleTests.subtest_58_bundled_configurator_loads         | every bundle's own configurator loads the bundle Kconfig |
| 59 | P1  | KconfigDiscoveryTests.subtest_59_required_pair_checked_after_dependencies | a dependency-gated member cannot leave a pair all off |
| 60 | P1  | KconfigDiscoveryTests.subtest_60_inbound_require_reference_dropped | a rule naming a pinned-on symbol is dropped from the bundle |

Two entry points (both wired so nothing is manual after initial setup, 60 subtests total):
  Python:  python3 test_configurator.py [-v] [-k PATTERN]
  Make:    make (builds build/bin/configurator) && make check   # via run-tests.sh
           or:  make test-configurator                          # direct target

Requires: python3 stdlib + a C compiler (cc/gcc).  No network, no pip packages.
"""

from __future__ import annotations

import http.client
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import unittest
from pathlib import Path
from typing import Dict, List, Optional, Tuple


def _find_repo_root(start: Path) -> Path:
    """Walk up from *start* to the repo root (robust to the build/bin symlink)."""
    for parent in [start, *start.parents]:
        if (parent / "tools" / "configurator" / "server.py").is_file():
            return parent
    raise RuntimeError("could not locate repo root (tools/configurator/server.py not found)")


REPO_ROOT = _find_repo_root(Path(__file__).resolve().parent)
CONFIGURATOR_DIR = REPO_ROOT / "tools" / "configurator"
SERVER_PY = CONFIGURATOR_DIR / "server.py"


def _load_testbed_config() -> None:
    """Load testbed/testbed.config into the environment (KEY=VALUE per line).

    Mirrors the C harness's iegd_igt_load_testbed() so this python subtest
    binary sees the same values (e.g. IEGD_KERNEL_HEADERS) without a manual
    export. A value already set in the real environment wins over the file.
    """
    default_path = REPO_ROOT / "test" / "iegd-igt" / "testbed" / "testbed.config"
    cfg_path = Path(os.environ.get("IEGD_IGT_TESTBED_CONFIG", default_path))
    if not cfg_path.is_file():
        return
    for line in cfg_path.read_text(encoding="utf-8").splitlines():
        line = line.split("#", 1)[0].strip()
        if not line or "=" not in line:
            continue
        key, _, value = line.partition("=")
        key, value = key.strip(), value.strip()
        if len(value) >= 2 and value[0] == value[-1] and value[0] in "\"'":
            value = value[1:-1]
        os.environ.setdefault(key, value)


_load_testbed_config()

# Import the server module directly so we can drive create_bundle()/validation
# without a socket, and reuse its component list as the source of truth.
sys.path.insert(0, str(CONFIGURATOR_DIR))
import server as configurator  # noqa: E402


def _cc() -> Optional[str]:
    """Return an available C compiler, or None so compile tests self-skip."""
    return shutil.which("cc") or shutil.which("gcc")


def _kernel_headers_dir() -> Path:
    """Resolve KDIR: IEGD_KERNEL_HEADERS (testbed.config) if set, else the default."""
    override = os.environ.get("IEGD_KERNEL_HEADERS")
    if override:
        return Path(override)
    return Path(f"/lib/modules/{os.uname().release}/build")


def _have_kernel_headers() -> bool:
    """True if the resolved kernel-build dir (see _kernel_headers_dir) exists."""
    return _kernel_headers_dir().exists()


def _kconfig_conf_tool() -> Optional[Path]:
    """Path to the kernel's prebuilt Kconfig front-end, or None if absent."""
    conf = _kernel_headers_dir() / "scripts" / "kconfig" / "conf"
    return conf if os.access(conf, os.X_OK) else None


def _safe_extract(tar: tarfile.TarFile, dest: Path) -> None:
    """Extract *tar* into *dest*, applying the 'data' filter when available.

    The 'data' filter (Python >= 3.12) rejects path-traversal and unsafe member
    metadata; on the 3.8 floor that filter doesn't exist, so members are
    validated manually (reject links; require the resolved path stay under
    dest) before extracting — defense in depth against a bad member name even
    though the archive is locally generated by create_bundle().
    """
    if hasattr(tarfile, "data_filter"):
        tar.extractall(dest, filter="data")
        return

    dest = dest.resolve()
    for member in tar.getmembers():
        if member.issym() or member.islnk():
            raise RuntimeError(f"refusing to extract link member: {member.name}")
        target = (dest / member.name).resolve()
        if target != dest and dest not in target.parents:
            raise RuntimeError(f"refusing to extract member outside dest: {member.name}")
    tar.extractall(dest)


def _config_symbols(config_text: str) -> Dict[str, bool]:
    """Parse a Kconfig .config/defconfig into {IEGD_ENABLE_<SYM>: bool}.

    Both forms are recognised: `CONFIG_X=y` (enabled) and the `# CONFIG_X is
    not set` comment Kconfig writes for disabled symbols.
    """
    symbols: Dict[str, bool] = {}
    for line in config_text.splitlines():
        line = line.strip()
        if line.startswith("CONFIG_IEGD_ENABLE_") and line.endswith("=y"):
            symbols[line[len("CONFIG_"):-2]] = True
        elif line.startswith("# CONFIG_IEGD_ENABLE_") and line.endswith(" is not set"):
            symbols[line[len("# CONFIG_"):-len(" is not set")]] = False
    return symbols


def _bundle_config(bundle: Path) -> Dict[str, bool]:
    """Return the IEGD_ENABLE_* symbols from a bundle's generated .config."""
    return _config_symbols((bundle / ".config").read_text())


def _bundle_flags(bundle: Path) -> Dict[str, int]:
    """Protocol flags for a bundle as 0/1, sourced from its generated .config.

    The bundle Makefile keeps `-DIEGD_ENABLE_<P>=$(IEGD_ENABLE_<P>)` and maps
    those from .config at build time, so .config -- not the Makefile -- is the
    single source of truth for what a variant was built with.
    """
    config = _bundle_config(bundle)
    return {
        proto.lower(): int(config.get(f"IEGD_ENABLE_{proto}", False))
        for proto in ("HDMI", "DP", "EDID", "RENDER")
    }


# ---------------------------------------------------------------------------
# Prerequisites
# ---------------------------------------------------------------------------
class PrereqTests(unittest.TestCase):
    """The environment and the tool itself are in a runnable state."""

    def subtest_01_interpreter_version_supported(self) -> None:
        """@brief Confirms the interpreter running this harness is >= 3.8."""
        # Same interpreter (sys.executable) is what later tests spawn the server with.
        print(f"interpreter={sys.executable} version={sys.version_info[:3]}", flush=True)
        self.assertGreaterEqual(sys.version_info[:2], (3, 8))

    def subtest_02_c_compiler_available(self) -> None:
        """@brief Confirms cc/gcc is on PATH; skips compile-dependent layers if absent."""
        # Compile layers self-skip without cc; surfaced here as an explicit signal.
        cc = _cc()
        print(f"compiler={cc}", flush=True)
        if cc is None:
            self.skipTest("no C compiler (cc/gcc) on PATH")

    def subtest_03_server_module_api_surface(self) -> None:
        """@brief Confirms server.py exposes create_bundle/validate_selection."""
        print(
            f"server.py={SERVER_PY} exists={SERVER_PY.is_file()} "
            f"has_create_bundle={hasattr(configurator, 'create_bundle')} "
            f"has_validate_selection={hasattr(configurator, 'validate_selection')}",
            flush=True,
        )
        self.assertTrue(hasattr(configurator, "create_bundle"))
        self.assertTrue(hasattr(configurator, "validate_selection"))
        self.assertTrue(SERVER_PY.is_file())

    def subtest_04_make_configurator_serves(self) -> None:
        """@brief Confirms `python3 server.py --host --port` starts and answers a GET."""
        port = _free_port()
        print(f"port={port}", flush=True)
        proc = subprocess.Popen(
            [sys.executable, str(SERVER_PY), "--host", "127.0.0.1", "--port", str(port)],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        try:
            served = False
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline and proc.poll() is None:
                try:
                    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=1)
                    conn.request("GET", "/api/components")
                    served = conn.getresponse().status == 200
                    conn.close()
                    break
                except OSError:
                    time.sleep(0.1)
            print(f"served={served}", flush=True)
            if not served:
                # Surface the server's own stdout/stderr so a bind/startup failure is diagnosable from the log.
                proc.terminate()
                try:
                    out, _ = proc.communicate(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    out, _ = proc.communicate(timeout=5)
                self.fail(f"server.py did not answer /api/components; output:\n{out}")
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)
            if proc.stdout:
                proc.stdout.close()


# ---------------------------------------------------------------------------
# Shared server + bundle fixtures
#
# The configurator server starts two ways, wrapped as _Transport subclasses:
#   case a — subprocess:  python3 server.py --host --port  (the CLI path)
#   case b — in-process:  ConfiguratorHandler served on a thread
#
# HttpApiTests runs each check under both transports; the transport classes
# below differ only in how they bring the server up and down.
# ---------------------------------------------------------------------------
import io  # noqa: E402


def _free_port() -> int:
    """Reserve an ephemeral TCP port, then release it for the server to claim."""
    import socket

    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


# ---------------------------------------------------------------------------
# Download-folder retention (tools/configurator/output).
#
# The tool writes iegd-<slug>-bundle-<UTC>.tar.gz and never overwrites, so
# archives would accumulate unbounded.  Policy — delete-before-start, keep the
# last run:
#   * _wipe_output_once(): the first download in a process clears the folder.
#   * _prune_output_to_latest_per_variant(): after a download-generating class,
#     keep only the newest archive per variant slug (at most three survive).
# ---------------------------------------------------------------------------
_OUTPUT_WIPED = False
_ARCHIVE_RE = re.compile(r"iegd-(?P<slug>.+)-bundle-\d{8}T\d{6}Z\.tar\.gz$")


def _wipe_output_once() -> None:
    """Delete-before-start: clear the tool output dir once per process."""
    global _OUTPUT_WIPED
    if _OUTPUT_WIPED:
        return
    if configurator.OUTPUT_ROOT.exists():
        for path in configurator.OUTPUT_ROOT.glob("iegd-*-bundle-*.tar.gz"):
            path.unlink(missing_ok=True)
    _OUTPUT_WIPED = True

def _prune_output_to_latest_per_variant() -> None:
    """Keep only the newest archive per variant slug; delete the others."""
    if not configurator.OUTPUT_ROOT.exists():
        return
    # Fixed-width UTC timestamps -> lexicographic sort == chronological.
    archives = sorted(configurator.OUTPUT_ROOT.glob("iegd-*-bundle-*.tar.gz"))
    latest: Dict[str, Path] = {}
    for path in archives:
        match = _ARCHIVE_RE.match(path.name)
        if match:
            latest[match.group("slug")] = path
    keep = set(latest.values())
    for path in archives:
        if path not in keep:
            path.unlink(missing_ok=True)

# ---------------------------------------------------------------------------
# HTTP API surface.
#
# The configurator server can be started two ways.  Each check must hold for
# both, so a single subtest runs its body under both transports as sub-cases:
#     case a — `python3 server.py` as a separate process (the make-target path)
#     case b — ConfiguratorHandler on an in-process background thread
# A subtest fails if EITHER case fails; subTest reports which one.
# ---------------------------------------------------------------------------
class _Transport:
    """Start/stop one configurator server; exposes .port once started."""

    label = "transport"

    def start(self) -> None:
        raise NotImplementedError

    def stop(self) -> None:
        raise NotImplementedError

class SubprocessTransport(_Transport):
    """case a: spawn `python3 server.py --host --port` (the customer path)."""

    label = "case a: server.py subprocess"

    def start(self) -> None:
        self.port = _free_port()
        self.proc = subprocess.Popen(
            [sys.executable, str(SERVER_PY), "--host", "127.0.0.1", "--port", str(self.port)],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        # Poll the real socket until the server answers (or fail fast if the
        # process died on startup).
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                out = self.proc.stdout.read() if self.proc.stdout else ""
                raise RuntimeError(f"server.py exited during startup:\n{out}")
            try:
                conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=1)
                conn.request("GET", "/api/components")
                conn.getresponse().read()
                conn.close()
                return
            except OSError:
                time.sleep(0.1)
        raise RuntimeError("server.py did not start serving within 15s")

    def stop(self) -> None:
        self.proc.terminate()
        try:
            self.proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=5)
        if self.proc.stdout:
            self.proc.stdout.close()

class InProcessTransport(_Transport):
    """case b: serve ConfiguratorHandler on a background daemon thread."""

    label = "case b: in-process handler"

    def start(self) -> None:
        from http.server import ThreadingHTTPServer

        self.httpd = ThreadingHTTPServer(("127.0.0.1", 0), configurator.ConfiguratorHandler)
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    def stop(self) -> None:
        self.httpd.shutdown()
        self.httpd.server_close()
        self.thread.join(timeout=5)

class HttpApiTests(unittest.TestCase):
    """API-contract + stress/concurrency checks against the HTTP surface.

    Each subtest runs its body under both transports (case a: server.py
    subprocess, case b: in-process handler) via subTest and fails if either
    case fails.  Both servers are started once for the class and reused.
    """

    TRANSPORTS = (SubprocessTransport, InProcessTransport)

    @classmethod
    def setUpClass(cls) -> None:
        _wipe_output_once()
        cls.transports = [transport_cls() for transport_cls in cls.TRANSPORTS]
        for transport in cls.transports:
            transport.start()

    @classmethod
    def tearDownClass(cls) -> None:
        for transport in cls.transports:
            transport.stop()
        _prune_output_to_latest_per_variant()

    def _for_each_transport(self, check) -> None:
        """Run *check(transport)* under every transport as a sub-case.

        subTest records a failure per case without aborting the others, so both
        cases always run and the subtest fails if either one does.
        """
        for transport in self.transports:
            with self.subTest(case=transport.label):
                self.port = transport.port
                self.start_method = transport.label
                check(transport)

    def _request(self, method: str, path: str, body: Optional[dict] = None, timeout: float = 120):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=timeout)
        payload = json.dumps(body) if body is not None else None
        conn.request(method, path, body=payload)
        resp = conn.getresponse()
        data = resp.read()
        conn.close()
        return resp.status, data

    def _download(self, sel: dict, timeout: float = 120) -> bytes:
        """POST a selection, assert a REAL bundle file came back, return bytes.

        Validates the download at every call: HTTP 200, gzip magic, and that the
        payload opens as a non-empty tar whose entries include the baked Makefile
        — i.e. an actually-usable bundle, not just a 200 with a truncated body.
        """
        status, data = self._request("POST", "/api/generate", {"components": sel}, timeout)
        self.assertEqual(status, 200, f"{sel} via {self.start_method}: HTTP {status}")
        self.assertEqual(data[:2], b"\x1f\x8b", f"{sel}: body is not gzip")
        with tarfile.open(fileobj=io.BytesIO(data), mode="r:gz") as tar:
            names = tar.getnames()
        has_makefile = any(n.endswith("/Makefile") for n in names)
        print(
            f"[{self.start_method}] sel={sel} status={status} size={len(data)} "
            f"gzip=True entries={len(names)} has_makefile={has_makefile}",
            flush=True,
        )
        self.assertTrue(names, f"{sel}: empty archive")
        self.assertTrue(has_makefile, f"{sel}: no Makefile in bundle")
        return data

    # --- API contract ---------------------------------------------------
    def subtest_05_components_listed(self) -> None:
        """@brief Confirms /api/components lists every Kconfig option, all default=True."""
        def check(_transport) -> None:
            status, data = self._request("GET", "/api/components")
            components = json.loads(data)["components"] if status == 200 else []
            print(f"[{self.start_method}] status={status} components={components}", flush=True)
            self.assertEqual(status, 200)
            keys = {c["key"] for c in components}
            self.assertEqual(
                keys, {"ptl", "tgl", "tgl_dkl", "tgl_combo", "hdmi", "dp", "edid", "render", "opengl_features", "sysfs"}
            )
            # All components ship enabled by default (customer's baseline bundle).
            defaults = {c["key"]: c["default"] for c in components}
            self.assertEqual(defaults, {key: True for key in keys})

        self._for_each_transport(check)

    def subtest_06_index_served(self) -> None:
        """@brief Confirms GET / serves the actual configurator HTML page."""
        def check(_transport) -> None:
            status, data = self._request("GET", "/")
            print(
                f"[{self.start_method}] status={status} len={len(data)} "
                f"has_html={b'<html' in data.lower()} "
                f"has_title={b'IEGD Customer Bundle Generator' in data}",
                flush=True,
            )
            self.assertEqual(status, 200)
            self.assertIn(b"<html", data.lower())
            self.assertIn(b"IEGD Customer Bundle Generator", data)

        self._for_each_transport(check)

    def subtest_07_unknown_path_404(self) -> None:
        """@brief Confirms an unknown path returns 404 with an error JSON body."""
        def check(_transport) -> None:
            status, data = self._request("GET", "/does-not-exist")
            print(f"[{self.start_method}] status={status} body={data!r}", flush=True)
            self.assertEqual(status, 404)
            self.assertIn("not found", json.loads(data)["error"])

        self._for_each_transport(check)

    def subtest_08_hdmi_only_downloads(self) -> None:
        """@brief Confirms POST hdmi-only selection returns a valid gzip bundle."""
        self._for_each_transport(lambda _t: self._download({"dp": False, "hdmi": True}))

    def subtest_09_dp_only_downloads(self) -> None:
        """@brief Confirms POST dp-only selection returns a valid gzip bundle."""
        self._for_each_transport(lambda _t: self._download({"dp": True, "hdmi": False}))

    def subtest_10_both_downloads(self) -> None:
        """@brief Confirms POST dp+hdmi selection returns a valid gzip bundle."""
        self._for_each_transport(lambda _t: self._download({"dp": True, "hdmi": True}))

    def subtest_11_exclude_both_rejected(self) -> None:
        """@brief Confirms disabling both protocols is rejected with HTTP 400."""
        def check(_transport) -> None:
            status, data = self._request(
                "POST", "/api/generate", {"components": {"dp": False, "hdmi": False}}
            )
            print(f"[{self.start_method}] status={status} body={data!r}", flush=True)
            self.assertEqual(status, 400)
            self.assertIn("At least one", json.loads(data)["error"])

        self._for_each_transport(check)

    def subtest_12_non_bool_rejected(self) -> None:
        """@brief Confirms a non-boolean component value is rejected with HTTP 400."""
        def check(_transport) -> None:
            status, data = self._request(
                "POST", "/api/generate", {"components": {"dp": "yes", "hdmi": True}}
            )
            print(f"[{self.start_method}] status={status} body={data!r}", flush=True)
            self.assertEqual(status, 400)
            self.assertIn("true or false", json.loads(data)["error"])

        self._for_each_transport(check)

    # --- stress / concurrency -------------------------------------------
    def subtest_13_repeated_regeneration(self) -> None:
        """@brief Confirms repeated generation of the same selection stays valid."""
        def check(_transport) -> None:
            for _ in range(4):
                self._download({"dp": True, "hdmi": True})

        self._for_each_transport(check)

    def subtest_14_concurrent_downloads(self) -> None:
        """@brief Confirms parallel generate requests for different selections stay valid."""
        # Tests integrity under concurrency, not throughput.
        def check(_transport) -> None:
            errors: List[str] = []
            oks: List[str] = []
            lock = threading.Lock()

            def worker(sel: dict) -> None:
                try:
                    self._download(sel, timeout=180)
                    with lock:
                        oks.append(str(sel))
                except Exception as exc:  # noqa: BLE001 - surface the real cause
                    with lock:
                        errors.append(f"{sel}: {type(exc).__name__}: {exc}")

            sels = [
                {"dp": True, "hdmi": False},
                {"dp": False, "hdmi": True},
                {"dp": True, "hdmi": True},
            ]
            threads = [threading.Thread(target=worker, args=(s,)) for s in sels]
            for t in threads:
                t.start()
            for t in threads:
                t.join(timeout=200)
            self.assertEqual(errors, [], f"concurrent downloads via {self.start_method} failed: {errors}")
            self.assertEqual(len(oks), len(sels))

        self._for_each_transport(check)

    def subtest_15_server_restart(self) -> None:
        """@brief Confirms a stopped+restarted transport keeps serving valid bundles.

        Runs last (subtest_15 sorts last), so the restarted servers are the
        ones tearDownClass cleans up.
        """
        def check(transport) -> None:
            transport.stop()
            transport.start()
            self.port = transport.port
            status, _ = self._request("GET", "/api/components")
            print(f"[{self.start_method}] restarted_port={self.port} status={status}", flush=True)
            self.assertEqual(status, 200)
            self._download({"dp": True, "hdmi": True})

        self._for_each_transport(check)

    def subtest_56_exclude_all_platforms_rejected(self) -> None:
        """@brief Confirms disabling every platform is rejected with HTTP 400."""
        def check(_transport) -> None:
            status, data = self._request(
                "POST", "/api/generate", {"components": {"ptl": False, "tgl": False}}
            )
            print(f"[{self.start_method}] status={status} body={data!r}", flush=True)
            self.assertEqual(status, 400)
            self.assertIn("platform", json.loads(data)["error"])

        self._for_each_transport(check)

class BundleMixin:
    """Generate the three variant bundles once per class and extract them."""

    variants = {
        "both": {"ptl": True, "tgl": True, "dp": True, "hdmi": True, "edid": True, "render": True},
        "dp_only": {"ptl": True, "tgl": True, "dp": True, "hdmi": False, "edid": True, "render": True},
        "hdmi_only": {"ptl": True, "tgl": True, "dp": False, "hdmi": True, "edid": True, "render": True},
        "edid_disabled": {"ptl": True, "tgl": True, "dp": True, "hdmi": True, "edid": False, "render": True},
        "display_only": {"ptl": True, "tgl": True, "dp": True, "hdmi": True, "edid": True, "render": False},
        "tgl_only": {"ptl": False, "tgl": True, "dp": True, "hdmi": True, "edid": True, "render": True},
        "ptl_only": {"ptl": True, "tgl": False, "dp": True, "hdmi": True, "edid": True, "render": True},
    }

    @classmethod
    def setUpClass(cls) -> None:
        cls._tmp = tempfile.TemporaryDirectory(prefix="cfg-test-")
        root = Path(cls._tmp.name)
        cls.bundles: Dict[str, Path] = {}
        for name, sel in cls.variants.items():
            enabled = configurator.validate_selection(sel)
            archive = configurator.create_bundle(enabled)
            dest = root / name
            dest.mkdir()
            with tarfile.open(archive) as tar:
                _safe_extract(tar, dest)
            archive.unlink(missing_ok=True)
            (bundle_dir,) = [p for p in dest.iterdir() if p.is_dir()]
            cls.bundles[name] = bundle_dir

    @classmethod
    def tearDownClass(cls) -> None:
        cls._tmp.cleanup()

# Fixed, persisted work dir for the kernel layers.  Must live outside REPO_ROOT:
# create_bundle() copies the whole repo tree, so an in-repo work dir would be
# copied into every bundle.  The fixed (non-timestamped) path lets setUpClass
# wipe it explicitly and keeps it inspectable until the next run.  A single
# shared path is used for every run; BuildTests and KernelInitTests reuse it.
KERNEL_WORK_ROOT = Path(tempfile.gettempdir()) / "iegd-configurator-work"

class KernelBundleMixin:
    """Generate + extract the three variants into a fixed, persisted work dir.

    Unlike BundleMixin (auto-wiped tempdir), the kernel layers keep the extracted
    tree and built .ko so a BUILD_FAILED / GATE_LEAK artifact survives for
    inspection.  setUpClass wipes and re-extracts (clean start); tearDownClass
    retains the artifacts unless IEGD_CFG_KEEP_WORK=0.
    """

    variants = BundleMixin.variants

    @classmethod
    def setUpClass(cls) -> None:
        shutil.rmtree(KERNEL_WORK_ROOT, ignore_errors=True)
        KERNEL_WORK_ROOT.mkdir(parents=True, exist_ok=True)
        cls.bundles: Dict[str, Path] = {}
        for name, sel in cls.variants.items():
            enabled = configurator.validate_selection(sel)
            archive = configurator.create_bundle(enabled)
            dest = KERNEL_WORK_ROOT / name
            dest.mkdir()
            with tarfile.open(archive) as tar:
                _safe_extract(tar, dest)
            archive.unlink(missing_ok=True)
            (bundle_dir,) = [p for p in dest.iterdir() if p.is_dir()]
            cls.bundles[name] = bundle_dir

    @classmethod
    def tearDownClass(cls) -> None:
        if os.environ.get("IEGD_CFG_KEEP_WORK") == "0":
            shutil.rmtree(KERNEL_WORK_ROOT, ignore_errors=True)

# ---------------------------------------------------------------------------
# Bundle structure: pruning, generated Kconfig files, skip rules, manifest.
# ---------------------------------------------------------------------------
class BundleTests(BundleMixin, unittest.TestCase):
    def subtest_16_dp_files_pruned_when_disabled(self) -> None:
        """@brief Confirms dp.c/dp.h exist iff DP is enabled in the selection."""
        self.assertTrue((self.bundles["both"] / "hal/display/dp.c").exists())
        self.assertTrue((self.bundles["dp_only"] / "hal/display/dp.c").exists())
        self.assertFalse((self.bundles["hdmi_only"] / "hal/display/dp.c").exists())
        self.assertFalse((self.bundles["hdmi_only"] / "hal/display/dp.h").exists())

    def subtest_17_hdmi_files_pruned_when_disabled(self) -> None:
        """@brief Confirms hdmi.c/hdmi.h exist iff HDMI is enabled in the selection."""
        self.assertTrue((self.bundles["both"] / "hal/display/hdmi.c").exists())
        self.assertTrue((self.bundles["hdmi_only"] / "hal/display/hdmi.c").exists())
        self.assertFalse((self.bundles["dp_only"] / "hal/display/hdmi.c").exists())
        self.assertFalse((self.bundles["dp_only"] / "hal/display/hdmi.h").exists())

    def subtest_18_generated_config_symbols(self) -> None:
        """@brief Confirms .config/defconfig carry every symbol + dependency per variant."""
        # Every symbol the configurator emits, for every variant: an incorrect
        # mapping (e.g. SYSFS left enabled in a display-only bundle, whose
        # Makefile prunes ial/iegd_sysfs.c regardless) fails here.
        on_display = {
            "IEGD_ENABLE_PTL": True,
            "IEGD_ENABLE_TGL": True,
            "IEGD_ENABLE_TGL_DKL": True,
            "IEGD_ENABLE_TGL_COMBO": True,
            "IEGD_ENABLE_HDMI": True,
            "IEGD_ENABLE_DP": True,
            "IEGD_ENABLE_EDID": True,
            "IEGD_ENABLE_RENDER": True,
            "IEGD_ENABLE_OPENGL_FEATURES": True,
            "IEGD_ENABLE_SYSFS": True,
        }
        expected = {
            "both": {**on_display},
            "dp_only": {**on_display, "IEGD_ENABLE_HDMI": False},
            "hdmi_only": {**on_display, "IEGD_ENABLE_DP": False, "IEGD_ENABLE_TGL_DKL": False},
            "edid_disabled": {**on_display, "IEGD_ENABLE_EDID": False},
            "display_only": {
                **on_display,
                "IEGD_ENABLE_RENDER": False,
                "IEGD_ENABLE_OPENGL_FEATURES": False,
                "IEGD_ENABLE_SYSFS": False,
            },
            "tgl_only": {**on_display, "IEGD_ENABLE_PTL": False},
            "ptl_only": {**on_display, "IEGD_ENABLE_TGL": False, "IEGD_ENABLE_TGL_DKL": False},
        }
        for name, want in expected.items():
            bundle = self.bundles[name]
            config = _bundle_config(bundle)
            defconfig = _config_symbols((bundle / "defconfig").read_text())
            print(f"variant={name:<13} .config={config}  expected={want}", flush=True)
            self.assertEqual(config, want, f"{name}: .config {config} != {want}")
            self.assertEqual(defconfig, want, f"{name}: defconfig {defconfig} != {want}")

            # Kconfig dependencies the generated config must never violate.
            self.assertTrue(
                config["IEGD_ENABLE_HDMI"] or config["IEGD_ENABLE_DP"],
                f"{name}: neither HDMI nor DP enabled",
            )
            self.assertTrue(
                config["IEGD_ENABLE_PTL"] or config["IEGD_ENABLE_TGL"],
                f"{name}: no platform enabled",
            )
            if config["IEGD_ENABLE_EDID"]:
                self.assertTrue(
                    config["IEGD_ENABLE_HDMI"] or config["IEGD_ENABLE_DP"],
                    f"{name}: EDID enabled without HDMI or DP",
                )
            if not config["IEGD_ENABLE_RENDER"]:
                self.assertFalse(
                    config["IEGD_ENABLE_OPENGL_FEATURES"], f"{name}: OpenGL features without render"
                )
                self.assertFalse(config["IEGD_ENABLE_SYSFS"], f"{name}: sysfs without render")

    def subtest_40_pruned_options_not_selectable(self) -> None:
        """@brief Confirms a pruned component cannot be re-enabled via menuconfig/allyesconfig."""
        # The bundle physically removes an excluded component's sources, so a
        # customer who flips the symbol back on would build against files that
        # are not there.  constrain_kconfig() strips the prompt and forces the
        # symbol off; allyesconfig is the strongest check that it stuck.
        conf = _kconfig_conf_tool()
        if conf is None:
            self.skipTest("reason=NO_KCONFIG_TOOL kernel scripts/kconfig/conf not available")

        pruned = {
            "dp_only": ["IEGD_ENABLE_HDMI"],
            "hdmi_only": ["IEGD_ENABLE_DP"],
            "edid_disabled": ["IEGD_ENABLE_EDID"],
            "display_only": ["IEGD_ENABLE_RENDER", "IEGD_ENABLE_OPENGL_FEATURES", "IEGD_ENABLE_SYSFS"],
            "tgl_only": ["IEGD_ENABLE_PTL"],
            "ptl_only": ["IEGD_ENABLE_TGL"],
        }
        for name, symbols in pruned.items():
            bundle = self.bundles[name]
            out = bundle / ".config.allyes"
            env = {**os.environ, "KCONFIG_CONFIG": str(out)}
            proc = subprocess.run(
                [str(conf), "--allyesconfig", "Kconfig"],
                cwd=str(bundle),
                capture_output=True,
                text=True,
                env=env,
            )
            self.assertEqual(proc.returncode, 0, f"{name}: allyesconfig failed:\n{proc.stderr}")

            got = _config_symbols(out.read_text())
            enabled_after = [sym for sym in symbols if got.get(sym)]
            print(
                f"variant={name:<13} allyesconfig re-enabled={enabled_after or 'none'} "
                f"(expected none of {symbols})",
                flush=True,
            )
            self.assertEqual(
                enabled_after, [], f"{name}: allyesconfig re-enabled pruned component(s) {enabled_after}"
            )

            # Every component that IS shipped must stay enabled, or the
            # constraint has been applied too broadly.
            kept = sorted(sym for sym, on in _bundle_config(bundle).items() if on)
            dropped = [sym for sym in kept if not got.get(sym)]
            self.assertEqual(dropped, [], f"{name}: allyesconfig failed to enable kept symbol(s) {dropped}")

    def subtest_41_minimal_configs_buildable(self) -> None:
        """@brief Confirms allnoconfig/all-off keep a protocol; no platform is pinned or rejected by make."""
        # The Makefile rejects a configuration without a display protocol or a
        # platform.  Kconfig must make the protocol state unreachable, in the
        # repo and in every bundle (a single-protocol bundle has to pin its
        # survivor).  The two platforms are independent options, which Kconfig
        # cannot tie together, so a tree that ships both can reach "no platform"
        # and the Makefile must refuse it; a single-platform bundle pins its own.
        conf = _kconfig_conf_tool()
        if conf is None:
            self.skipTest("reason=NO_KCONFIG_TOOL kernel scripts/kconfig/conf not available")

        all_off = "".join(
            f"# CONFIG_IEGD_ENABLE_{sym} is not set\n"
            for sym in ("PTL", "TGL", "HDMI", "DP", "EDID", "RENDER", "OPENGL_FEATURES", "SYSFS")
        )
        trees = {"repo": REPO_ROOT, **self.bundles}
        with tempfile.TemporaryDirectory(prefix="cfg-min-") as tmp:
            for name, tree in trees.items():
                for mode in ("allnoconfig", "olddefconfig"):
                    out = Path(tmp) / f"{name}.{mode}"
                    if mode == "olddefconfig":
                        out.write_text(all_off)
                    env = {**os.environ, "KCONFIG_CONFIG": str(out)}
                    proc = subprocess.run(
                        [str(conf), f"--{mode}", "Kconfig"],
                        cwd=str(tree),
                        capture_output=True,
                        text=True,
                        env=env,
                    )
                    self.assertEqual(proc.returncode, 0, f"{name}: {mode} failed:\n{proc.stderr}")

                    got = _config_symbols(out.read_text())
                    enabled = sorted(sym for sym, on in got.items() if on)
                    print(f"variant={name:<13} {mode:<12} enabled={enabled}", flush=True)
                    self.assertTrue(
                        got.get("IEGD_ENABLE_HDMI") or got.get("IEGD_ENABLE_DP"),
                        f"{name}: {mode} left no display protocol enabled",
                    )
                    if not (got.get("IEGD_ENABLE_PTL") or got.get("IEGD_ENABLE_TGL")):
                        make = subprocess.run(
                            ["make", "-n", f"IEGD_KCONFIG_CONFIG={out}", "all"],
                            cwd=str(tree),
                            capture_output=True,
                            text=True,
                        )
                        self.assertNotEqual(make.returncode, 0, f"{name}: {mode} no-platform config was accepted")
                        self.assertIn("At least one platform", make.stdout + make.stderr, f"{name}: {mode}")
                    # The protocol a bundle ships must be the one left on.  A
                    # promptless symbol forced to n is omitted from the file.
                    protos = (bool(got.get("IEGD_ENABLE_HDMI")), bool(got.get("IEGD_ENABLE_DP")))
                    if name == "dp_only":
                        self.assertEqual(protos, (False, True), f"{name}: {mode} protocols (HDMI, DP)")
                    if name == "hdmi_only":
                        self.assertEqual(protos, (True, False), f"{name}: {mode} protocols (HDMI, DP)")
                    # Likewise for the platform: a single-platform bundle must
                    # keep the platform it ships and not the pruned one.
                    platforms = (bool(got.get("IEGD_ENABLE_PTL")), bool(got.get("IEGD_ENABLE_TGL")))
                    if name == "tgl_only":
                        self.assertEqual(platforms, (False, True), f"{name}: {mode} platforms (PTL, TGL)")
                    if name == "ptl_only":
                        self.assertEqual(platforms, (True, False), f"{name}: {mode} platforms (PTL, TGL)")

    def subtest_58_bundled_configurator_loads(self) -> None:
        """@brief Confirms each bundle's own configurator can read the bundle's Kconfig."""
        # `make configurator` in a bundle runs the bundled server.py, which reads
        # the bundle Kconfig at import.  constrain_kconfig() rewrites that file
        # (promptless, pinned symbols), so its output must still be loadable.
        code = "import sys; sys.path.insert(0, sys.argv[1]); import server; server.list_components()"
        for name, bundle in self.bundles.items():
            proc = subprocess.run(
                [sys.executable, "-I", "-c", code, str(bundle / "tools" / "configurator")],
                capture_output=True,
                text=True,
            )
            print(f"variant={name:<13} bundled configurator rc={proc.returncode}", flush=True)
            self.assertEqual(proc.returncode, 0, f"{name}: bundled configurator failed:\n{proc.stderr}")

    def subtest_39_makefile_not_rewritten(self) -> None:
        """@brief Confirms the bundle Makefile still sources every flag from .config."""
        # The configurator must not bake constants into the Makefile: that
        # desynchronises the C macros from .config after `make menuconfig`.
        pristine = (REPO_ROOT / "Makefile").read_text()
        for name in self.variants:
            makefile = (self.bundles[name] / "Makefile").read_text()
            print(f"variant={name:<13} Makefile unmodified={makefile == pristine}", flush=True)
            self.assertEqual(makefile, pristine, f"{name}: bundle Makefile was rewritten")
            for feature in ("PTL", "TGL", "HDMI", "DP", "EDID", "RENDER"):
                self.assertIn(
                    f"-DIEGD_ENABLE_{feature}=$(IEGD_ENABLE_{feature})",
                    makefile,
                    f"{name}: -DIEGD_ENABLE_{feature} no longer derives from .config",
                )

    def subtest_19_skip_rules(self) -> None:
        """@brief Confirms .git/obj/*.o/*.ko/output are excluded from the bundle."""
        root = self.bundles["both"]
        git_hits = list(root.rglob(".git"))
        obj_hits = [p for p in root.rglob("obj") if p.is_dir()]
        o_hits = list(root.rglob("*.o"))
        ko_hits = list(root.rglob("*.ko"))
        output_exists = (root / "tools/configurator/output").exists()
        print(
            f".git={len(git_hits)} obj/={len(obj_hits)} *.o={len(o_hits)} "
            f"*.ko={len(ko_hits)} output/exists={output_exists}  (all expected 0/False)",
            flush=True,
        )
        self.assertEqual(git_hits, [])
        self.assertEqual(obj_hits, [])
        self.assertEqual(o_hits, [])
        self.assertEqual(ko_hits, [])
        self.assertFalse(output_exists)

    def subtest_20_selection_manifest(self) -> None:
        """@brief Confirms selection.json + CUSTOMER_BUNDLE.md match the requested selection."""
        for name, sel in self.variants.items():
            manifest = json.loads(
                (self.bundles[name] / "tools/configurator/selection.json").read_text()
            )
            components = manifest["components"]
            readme_exists = (self.bundles[name] / "CUSTOMER_BUNDLE.md").exists()
            print(
                f"variant={name:<9} selection.json components={components}  "
                f"expected={sel}  CUSTOMER_BUNDLE.md exists={readme_exists}",
                flush=True,
            )
            # The manifest records every option; the requested ones must match.
            self.assertEqual({key: components[key] for key in sel}, sel)
            self.assertTrue(readme_exists)

    def subtest_36_edid_files_pruned_when_disabled(self) -> None:
        """@brief Confirms edid.c/info.c exist iff EDID is enabled in the selection."""
        self.assertTrue((self.bundles["both"] / "hal/display/edid.c").exists())
        self.assertTrue((self.bundles["both"] / "hal/display/info.c").exists())
        self.assertFalse((self.bundles["edid_disabled"] / "hal/display/edid.c").exists())
        self.assertFalse((self.bundles["edid_disabled"] / "hal/display/info.c").exists())

    def subtest_37_render_files_pruned_when_disabled(self) -> None:
        """@brief Confirms rendering implementations are absent from display-only bundles."""
        display_only = self.bundles["display_only"]
        render_files = configurator.COMPONENTS["render"].disabled_excludes
        self.assertTrue((self.bundles["both"] / "hal/guc.c").exists())
        for relative_path in render_files:
            self.assertFalse(display_only.joinpath(relative_path).exists(), relative_path)

    # Representative per-platform files, one from each directory the platform
    # code lives in.  The Kconfig lists a platform's files explicitly, so also
    # scan the bundle for anything following the platform naming convention: a
    # file added without updating the "# iegd-prune:" annotation fails here.
    PTL_FILES = (
        "hal/device_ptl.c",
        "hal/display/phy_ptl.h",
        "hal/display/dp_ptl.c",
        "hal/lrc_ptl.c",
        "hal/display/gmbus_map_wcl.c",
        "hal/platform/platform_ptl.c",
        "hal/platform/platform_wcl.c",
        "hal/regs/ptl_gt_regs.h",
    )
    TGL_FILES = (
        "hal/device_tgl.c",
        "hal/display/phy_tgl.c",
        "hal/display/dp_tgl.c",
        "hal/lrc_tgl.c",
        "hal/platform/platform_tgl.c",
        "hal/regs/tgl_display_regs.h",
    )

    def _assert_platform_pruned(self, shipped: str, pruned: str, files, leftover_globs) -> None:
        self.assertTrue(files)
        for relative_path in files:
            self.assertTrue((self.bundles["both"] / relative_path).exists(), relative_path)
            self.assertTrue((self.bundles[shipped] / relative_path).exists(), relative_path)
            self.assertFalse((self.bundles[pruned] / relative_path).exists(), relative_path)
        leftovers = [
            str(path.relative_to(self.bundles[pruned]))
            for pattern in leftover_globs
            for path in self.bundles[pruned].glob(pattern)
        ]
        print(f"variant={pruned:<9} leftover platform files={leftovers or 'none'}", flush=True)
        self.assertEqual(leftovers, [])

    def subtest_52_ptl_files_pruned_when_disabled(self) -> None:
        """@brief Confirms PTL/WCL platform files exist iff PTL is enabled in the selection."""
        self._assert_platform_pruned(
            "ptl_only", "tgl_only", self.PTL_FILES, ("hal/**/*_ptl.*", "hal/**/*_wcl.*", "hal/regs/ptl_*")
        )

    def subtest_53_tgl_files_pruned_when_disabled(self) -> None:
        """@brief Confirms TGL platform files exist iff TGL is enabled in the selection."""
        self._assert_platform_pruned("tgl_only", "ptl_only", self.TGL_FILES, ("hal/**/*_tgl.*", "hal/regs/tgl_*.h"))

# ---------------------------------------------------------------------------
# The option list comes from the Kconfig, so a new option needs no .py change.
# ---------------------------------------------------------------------------
class KconfigDiscoveryTests(unittest.TestCase):
    """Options, dependencies and pruned files are read from the Kconfig."""

    EXTRA = """
menu "Experimental"

config IEGD_ENABLE_FOO
\tbool "Foo feature"
\tdefault y
\tdepends on IEGD_ENABLE_DP && IEGD_ENABLE_RENDER
\t# iegd-prune: hal/display/gmbus_map_tgl.c
\thelp
\t  Foo does things.

\t  It needs both DP and rendering.

endmenu
"""

    def _use_kconfig(self, extra: str) -> None:
        """Point the configurator at the repo Kconfig plus *extra*, restoring it afterwards."""
        tmp = tempfile.TemporaryDirectory(prefix="cfg-kconfig-")
        self.addCleanup(tmp.cleanup)
        path = Path(tmp.name) / "Kconfig"
        path.write_text(configurator.KCONFIG_PATH.read_text() + extra)
        original = configurator.KCONFIG_PATH

        def restore() -> None:
            configurator.KCONFIG_PATH = original
            configurator.refresh_components()

        self.addCleanup(restore)
        configurator.KCONFIG_PATH = path
        configurator.refresh_components()

    def subtest_42_new_option_listed(self) -> None:
        """@brief Confirms an option added to Kconfig is served with no change to server.py."""
        self._use_kconfig(self.EXTRA)
        listing = configurator.list_components()
        foo = next(c for c in listing["components"] if c["key"] == "foo")
        print(f"foo={foo}", flush=True)
        self.assertEqual(foo["label"], "Foo feature")
        self.assertEqual(foo["description"], "Foo does things.")
        self.assertEqual(foo["note"], "It needs both DP and rendering.")
        self.assertEqual(foo["dependsOn"], ["and", ["sym", "dp"], ["sym", "render"]])
        self.assertEqual(foo["removalMode"], "physical-prune")
        self.assertGreater(foo["linesSaved"], 0)

    def subtest_43_dependencies_enforced(self) -> None:
        """@brief Confirms an option whose `depends on` is unmet is off in the generated .config."""
        self._use_kconfig(self.EXTRA)
        self.assertTrue(configurator.validate_selection({})["foo"])
        for sel in ({"dp": False}, {"render": False}):
            enabled = configurator.validate_selection(sel)
            self.assertFalse(enabled["foo"], sel)
            with tempfile.TemporaryDirectory() as td:
                configurator.configure_kconfig(Path(td), enabled)
                config = _config_symbols((Path(td) / ".config").read_text())
            self.assertFalse(config["IEGD_ENABLE_FOO"], sel)
        # HDMI/DP: at least one must remain, derived from `bool "HDMI" if DP`.
        with self.assertRaises(ValueError):
            configurator.validate_selection({"dp": False, "hdmi": False})

    def subtest_44_prune_annotation_used(self) -> None:
        """@brief Confirms `# iegd-prune:` files, and those of dependents, are the pruned set."""
        # BAR has no annotation, so it must stay build-gated.
        self._use_kconfig(self.EXTRA + '\nconfig IEGD_ENABLE_BAR\n\tbool "Bar"\n\tdefault y\n')
        components = configurator.COMPONENTS
        self.assertEqual(components["foo"].disabled_excludes, ("hal/display/gmbus_map_tgl.c",))
        # Foo depends on DP and RENDER, so disabling either also removes Foo's file.
        self.assertIn("hal/display/gmbus_map_tgl.c", components["dp"].disabled_excludes)
        self.assertIn("hal/display/gmbus_map_tgl.c", components["render"].disabled_excludes)
        # Rendering also takes its dependents (OpenGL, sysfs) with it.
        for path in ("hal/guc.c", "hal/buffer_bind.c", "ial/iegd_sysfs.c"):
            self.assertIn(path, components["render"].disabled_excludes)
        self.assertEqual(components["bar"].removal_mode, "build-gated")
        self.assertEqual(components["bar"].disabled_excludes, ())

    def subtest_45_unsupported_rejected(self) -> None:
        """@brief Confirms Kconfig syntax the configurator cannot honour is an error."""
        for extra in (
            "\nconfig IEGD_ENABLE_BAR\n\tbool \"Bar\"\n\tselect IEGD_ENABLE_DP\n",
            "\nconfig IEGD_ENABLE_BAR\n\tbool \"Bar\"\n\tdepends on IEGD_ENABLE_NOPE\n",
            "\nconfig IEGD_ENABLE_BAR\n\tbool \"Bar\"\n\tdepends on IEGD_ENABLE_BAR\n",
            "\nconfig IEGD_ENABLE_DP\n\tdefault n\n",
        ):
            with self.subTest(extra=extra):
                with tempfile.TemporaryDirectory() as td:
                    path = Path(td) / "Kconfig"
                    path.write_text(configurator.KCONFIG_PATH.read_text() + extra)
                    with self.assertRaises(ValueError):
                        configurator.KconfigModel.load(path)

    def subtest_46_string_continuation_counted(self) -> None:
        """@brief Confirms a backslash-continued string literal does not hide code after it."""
        source = 'const char *s = "hello\\\n/* still string";\nint x = 1;\n'
        self.assertEqual(configurator.count_code_lines(source), 3)
        self.assertEqual(configurator.count_code_lines('/* c */\nint y;\n// n\n'), 1)

    def subtest_47_mixed_whitespace_indent(self) -> None:
        """@brief Confirms tab and space indentation are compared in columns."""
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "Kconfig"
            path.write_text(
                "config A\n\tbool \"A\"\n\thelp\n\t  text\n        depends on B\n"
                "config B\n\tbool \"B\"\n"
            )
            sym = configurator.KconfigModel.load(path).by_name["A"]
        self.assertEqual(sym.depends, ["sym", "B"])
        self.assertEqual(sym.help, ("text",))

    def subtest_49_survivor_prerequisites_pinned(self) -> None:
        """@brief Confirms the option kept by a required pair also keeps its prerequisites."""
        self._use_kconfig(
            "\nconfig IEGD_ENABLE_FOO\n\tbool \"Foo\" if IEGD_ENABLE_OPENGL_FEATURES\n"
            "\t# iegd-prune: hal/display/gmbus_map_tgl.c\n\tdefault y\n"
        )
        enabled = {key: True for key in configurator.COMPONENTS}
        enabled["foo"] = False
        with tempfile.TemporaryDirectory() as td:
            bundle = Path(td)
            shutil.copy(configurator.KCONFIG_PATH, bundle / "Kconfig")
            configurator.constrain_kconfig(bundle, enabled)
            text = (bundle / "Kconfig").read_text()
        # Rendering must not stay selectable, or OpenGL could switch off with Foo.
        for symbol in ("IEGD_ENABLE_OPENGL_FEATURES", "IEGD_ENABLE_RENDER"):
            block = text.split(f"config {symbol}\n")[1].split("\nconfig ")[0]
            self.assertNotIn('bool "', block, symbol)
            self.assertIn("default y", block, symbol)

    def subtest_50_indented_config_in_menu(self) -> None:
        """@brief Confirms structural keywords parse at any indentation and bound rewrites."""
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "Kconfig"
            path.write_text(
                'menu "M"\n  config A\n\tbool "A"\n\thelp\n\t  config B is text\n'
                '  config B\n\tbool "B"\n\tdefault y\nendmenu\n'
            )
            model = configurator.KconfigModel.load(path)
            self.assertEqual([s.name for s in model.symbols], ["A", "B"])
            self.assertEqual(model.by_name["A"].help, ("config B is text",))
            lines = path.read_text().splitlines()
        configurator._make_promptless(lines, "A", False, "\t# reason")
        text = "\n".join(lines)
        self.assertIn('bool "B"', text)
        self.assertNotIn('bool "A"', text)

    def subtest_51_gated_counterpart_not_pinned(self) -> None:
        """@brief Confirms a build-gated counterpart does not force the survivor on."""
        self._use_kconfig(
            '\nconfig IEGD_ENABLE_FOO\n\tbool "Foo" if IEGD_ENABLE_TGL\n\tdefault y\n'
        )
        enabled = {key: True for key in configurator.COMPONENTS}
        enabled["foo"] = False
        with tempfile.TemporaryDirectory() as td:
            bundle = Path(td)
            shutil.copy(configurator.KCONFIG_PATH, bundle / "Kconfig")
            configurator.constrain_kconfig(bundle, enabled)
            text = (bundle / "Kconfig").read_text()
        block = text.split("config IEGD_ENABLE_TGL\n")[1].split("\nconfig ")[0]
        self.assertIn('bool "', block)

    def subtest_57_require_one_of_annotation(self) -> None:
        """@brief Confirms `# iegd-require-one-of:` keeps both options selectable but needs one."""
        # The platforms are independent checkboxes: neither prompt may be
        # conditional on the other, or menuconfig hides one when the other is off.
        listing = {c["key"]: c for c in configurator.list_components()["components"]}
        self.assertIsNone(listing["ptl"]["promptIf"])
        self.assertIsNone(listing["tgl"]["promptIf"])
        self.assertIn(["tgl", "ptl"], configurator.list_components()["requiredOneOf"])

        self._use_kconfig(
            '\nconfig IEGD_ENABLE_AAA\n\tbool "Aaa"\n\tdefault y\n'
            '\nconfig IEGD_ENABLE_BBB\n\tbool "Bbb"\n\t# iegd-require-one-of: IEGD_ENABLE_AAA\n\tdefault y\n'
        )
        self.assertIn(("IEGD_ENABLE_BBB", "IEGD_ENABLE_AAA"), configurator.MODEL.required_pairs())
        for sel in ({"aaa": False}, {"bbb": False}, {}):
            enabled = configurator.validate_selection(sel)
            self.assertEqual((enabled["aaa"], enabled["bbb"]), (sel.get("aaa", True), sel.get("bbb", True)))
        with self.assertRaises(ValueError):
            configurator.validate_selection({"aaa": False, "bbb": False})

        # The annotation names a selectable symbol, not a promptless one.
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "Kconfig"
            path.write_text(
                'config A\n\tbool "A"\n\t# iegd-require-one-of: B\nconfig B\n\tbool\n\tdefault y\n'
            )
            with self.assertRaises(ValueError):
                configurator.KconfigModel.load(path)

    def subtest_59_required_pair_checked_after_dependencies(self) -> None:
        """@brief Confirms a pair is also checked after dependencies resolve."""
        # AAA depends on CCC and BBB requires AAA.  AAA=on, BBB=off, CCC=off
        # passes a check of the raw choices but resolves AAA off as well.
        self._use_kconfig(
            '\nconfig IEGD_ENABLE_CCC\n\tbool "Ccc"\n\tdefault y\n'
            '\nconfig IEGD_ENABLE_AAA\n\tbool "Aaa"\n\tdepends on IEGD_ENABLE_CCC\n\tdefault y\n'
            '\nconfig IEGD_ENABLE_BBB\n\tbool "Bbb"\n\t# iegd-require-one-of: IEGD_ENABLE_AAA\n\tdefault y\n'
        )
        with self.assertRaises(ValueError):
            configurator.validate_selection({"aaa": True, "bbb": False, "ccc": False})
        # Turning BBB on keeps the pair satisfied whatever AAA resolves to.
        enabled = configurator.validate_selection({"aaa": True, "bbb": True, "ccc": False})
        self.assertEqual((enabled["aaa"], enabled["bbb"]), (False, True))
        # The raw-choice check for `if` pairs still applies: HDMI cannot be left off with DP off.
        with self.assertRaises(ValueError):
            configurator.validate_selection({"dp": False, "hdmi": False})

    def subtest_60_inbound_require_reference_dropped(self) -> None:
        """@brief Confirms a rule naming a symbol pinned on in a bundle is dropped, others kept."""
        # FOO stays selectable but requires PTL, which a PTL-only bundle makes
        # promptless.  FOO's rule must go or the bundle's configurator cannot load
        # its Kconfig; the AAA/BBB rule is between selectable symbols and must stay.
        self._use_kconfig(
            '\nconfig IEGD_ENABLE_FOO\n\tbool "Foo"\n\t# iegd-require-one-of: IEGD_ENABLE_PTL\n\tdefault y\n'
            '\nconfig IEGD_ENABLE_AAA\n\tbool "Aaa"\n\tdefault y\n'
            '\nconfig IEGD_ENABLE_BBB\n\tbool "Bbb"\n\t# iegd-require-one-of: IEGD_ENABLE_AAA\n\tdefault y\n'
        )
        enabled = configurator.validate_selection({"tgl": False})
        self.assertTrue(enabled["foo"])
        with tempfile.TemporaryDirectory() as td:
            bundle = Path(td)
            shutil.copy(configurator.KCONFIG_PATH, bundle / "Kconfig")
            configurator.constrain_kconfig(bundle, enabled)
            text = (bundle / "Kconfig").read_text()
            model = configurator.KconfigModel.load(bundle / "Kconfig")  # must not raise
        foo = text.split("config IEGD_ENABLE_FOO\n")[1].split("\nconfig ")[0]
        self.assertIn('bool "Foo"', foo)
        self.assertNotIn("iegd-require-one-of", foo)
        self.assertIn(("IEGD_ENABLE_BBB", "IEGD_ENABLE_AAA"), model.required_pairs())

    def subtest_48_help_dedent_ends_block(self) -> None:
        """@brief Confirms help ends at a line indented less than its first text line."""
        with tempfile.TemporaryDirectory() as td:
            path = Path(td) / "Kconfig"
            path.write_text(
                "config A\n        bool \"A\"\n        help\n          text\n"
                "         depends on B\nconfig B\n\tbool \"B\"\n"
            )
            sym = configurator.KconfigModel.load(path).by_name["A"]
        self.assertEqual(sym.depends, ["sym", "B"])
        self.assertEqual(sym.help, ("text",))


# ---------------------------------------------------------------------------
# Each generated bundle compiles as a real kernel module (slow but harmless).
#
# Plain `make` runs the out-of-tree build ($(MAKE) -C $(KDIR) M=$(PWD) modules);
# the selection is already captured in the bundle .config, so no extra flag is
# needed.  M=$(PWD) requires PWD in the child env (subprocess cwd= does not set
# it).  Runs by default; self-skips only when kernel headers are absent.
# ---------------------------------------------------------------------------

def _build_variant(bundle: Path) -> Tuple[bool, str, Optional[Path]]:
    """Run a plain `make -j` in *bundle*; return (ok, log_tail, ko_path).

    Writes build.log next to the bundle for post-mortem.  ko_path is the produced
    iegd.ko, or None if the build did not produce one.
    """
    env = {**os.environ, "PWD": str(bundle)}
    proc = subprocess.run(
        ["make", "-j", str(os.cpu_count() or 1), f"KDIR={_kernel_headers_dir()}"],
        cwd=bundle,
        env=env,
        capture_output=True,
        text=True,
        timeout=1800,
    )
    log = (proc.stdout or "") + "\n" + (proc.stderr or "")
    ko = bundle / "iegd.ko"
    ko_found = ko if ko.is_file() else None
    log += f"\nko_path={ko_found}\n"
    (bundle / "build.log").write_text(log, encoding="utf-8")
    return proc.returncode == 0 and ko_found is not None, log[-3000:], ko_found

class BuildTests(KernelBundleMixin, unittest.TestCase):
    def _build(self, name: str) -> None:
        if not _have_kernel_headers():
            self.skipTest(f"reason=NO_KERNEL_HEADERS no {_kernel_headers_dir()}")
        ok, tail, ko = _build_variant(self.bundles[name])
        self.assertTrue(ok, f"reason=BUILD_FAILED make failed in {name}:\n{tail}")
        self.assertIsNotNone(ko, f"reason=BUILD_FAILED no iegd.ko produced in {name}")
        print(f"ko_path={ko}")

    def subtest_21_both_variant_builds(self) -> None:
        """@brief Confirms the both-enabled variant builds a real iegd.ko."""
        self._build("both")

    def subtest_22_dp_only_variant_builds(self) -> None:
        """@brief Confirms the dp-only variant builds a real iegd.ko."""
        self._build("dp_only")

    def subtest_23_hdmi_only_variant_builds(self) -> None:
        """@brief Confirms the hdmi-only variant builds a real iegd.ko."""
        self._build("hdmi_only")

    def subtest_38_display_only_variant_builds(self) -> None:
        """@brief Confirms the physically-pruned display-only bundle builds."""
        self._build("display_only")

    def subtest_54_tgl_only_variant_builds(self) -> None:
        """@brief Confirms the TGL-only bundle (PTL/WCL pruned) builds a real iegd.ko."""
        self._build("tgl_only")

    def subtest_55_ptl_only_variant_builds(self) -> None:
        """@brief Confirms the PTL-only bundle (TGL pruned) builds a real iegd.ko."""
        self._build("ptl_only")


# ---------------------------------------------------------------------------
# Flag-guarded driver code behaves per selection (host compile, no device).
# ---------------------------------------------------------------------------
_PROBE_C = """
#include "iegd_display_caps.h"
#include <stdio.h>
int main(void) {
    printf("desc=%s\\n", iegd_supported_protocols_desc());
    printf("default=%d\\n", (int)iegd_default_display_proto());
    printf("sup_hdmi=%d\\n", (int)iegd_proto_supported(IEGD_PROTO_HDMI));
    printf("sup_dp=%d\\n", (int)iegd_proto_supported(IEGD_PROTO_DP));
    printf("sup_usbc=%d\\n", (int)iegd_proto_supported(IEGD_PROTO_DP_USBC));
    return 0;
}
"""


@unittest.skipUnless(_cc(), "no C compiler (cc/gcc) available")
class FunctionalTests(BundleMixin, unittest.TestCase):
    def _run_probe(self, bundle: Path) -> Dict[str, str]:
        flags = _bundle_flags(bundle)
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "probe.c"
            src.write_text(_PROBE_C)
            exe = Path(td) / "probe"
            proc = subprocess.run(
                [
                    _cc(),
                    f"-DIEGD_ENABLE_HDMI={flags['hdmi']}",
                    f"-DIEGD_ENABLE_DP={flags['dp']}",
                    "-I",
                    str(bundle / "cmn"),
                    str(src),
                    "-o",
                    str(exe),
                ],
                capture_output=True,
                text=True,
            )
            self.assertEqual(proc.returncode, 0, f"probe compile failed:\n{proc.stderr}")
            out = subprocess.run([str(exe)], capture_output=True, text=True, check=True)
        return dict(line.split("=", 1) for line in out.stdout.splitlines())

    def subtest_24_both_enabled_behavior(self) -> None:
        """@brief Confirms caps header reports HDMI+DP+USB-C all supported, HDMI default."""
        r = self._run_probe(self.bundles["both"])
        print(f"probe output: {r}", flush=True)
        self.assertEqual(r["desc"], "HDMI, DP, DP/USB-C")
        self.assertEqual(r["default"], "0")  # IEGD_PROTO_HDMI == 0
        self.assertEqual(r["sup_hdmi"], "1")
        self.assertEqual(r["sup_dp"], "1")
        self.assertEqual(r["sup_usbc"], "1")

    def subtest_25_dp_only_behavior(self) -> None:
        """@brief Confirms caps header reports only DP/USB-C supported, DP default."""
        r = self._run_probe(self.bundles["dp_only"])
        print(f"probe output: {r}", flush=True)
        self.assertEqual(r["desc"], "DP, DP/USB-C")
        self.assertEqual(r["default"], "1")  # IEGD_PROTO_DP == 1 (HDMI off)
        self.assertEqual(r["sup_hdmi"], "0")
        self.assertEqual(r["sup_dp"], "1")
        self.assertEqual(r["sup_usbc"], "1")

    def subtest_26_hdmi_only_behavior(self) -> None:
        """@brief Confirms caps header reports only HDMI supported, HDMI default."""
        r = self._run_probe(self.bundles["hdmi_only"])
        print(f"probe output: {r}", flush=True)
        self.assertEqual(r["desc"], "HDMI")
        self.assertEqual(r["default"], "0")  # IEGD_PROTO_HDMI == 0
        self.assertEqual(r["sup_hdmi"], "1")
        self.assertEqual(r["sup_dp"], "0")
        self.assertEqual(r["sup_usbc"], "0")


@unittest.skipUnless(_cc(), "no C compiler (cc/gcc) available")
class StaticAssertTests(unittest.TestCase):
    def subtest_27_both_off_fails_static_assert(self) -> None:
        """@brief Confirms HDMI=0 && DP=0 fails the header's compile-time static assert."""
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "probe.c"
            src.write_text('#include "iegd_display_caps.h"\nint main(void){return 0;}\n')
            proc = subprocess.run(
                [
                    _cc(),
                    "-DIEGD_ENABLE_HDMI=0",
                    "-DIEGD_ENABLE_DP=0",
                    "-I",
                    str(REPO_ROOT / "cmn"),
                    str(src),
                    "-o",
                    str(Path(td) / "probe"),
                ],
                capture_output=True,
                text=True,
            )
        print(
            f"compile returncode={proc.returncode}  stderr_tail={proc.stderr.strip()[-200:]!r}",
            flush=True,
        )
        self.assertNotEqual(proc.returncode, 0, "expected _Static_assert to fail the build")
        self.assertIn("display protocol", proc.stderr)


# ---------------------------------------------------------------------------
# Kernel load + functional proto gating (DISRUPTIVE: needs root; self-skips otherwise).
#
# Per variant: build the .ko -> unload the live driver -> insmod the variant .ko
# from the work dir -> run the original build/bin IGT binaries against /dev/iegd
# -> restore the original driver.  Load from the work dir, test from build/bin.
#
# Verdict model (pure-Python load-time /sys clamp, see _assert_proto_gate_matrix):
#   proto ENABLED  -> loading proto=<target> is preserved in /sys.
#   proto DISABLED -> loading proto=<target> clamps to the build default; a
#                     pruned build where nothing clamps is GATE_LEAK.
# The gate is observed purely at load time (module reload + /sys readback), with
# no INIT_DISPLAY ioctl.  The original driver is always restored via addCleanup.
# ---------------------------------------------------------------------------
_IS_ROOT = os.geteuid() == 0

IGT_ROOT = REPO_ROOT / "test" / "iegd-igt"
BIN_DIR = IGT_ROOT / "build" / "bin"
# Driver to restore after each variant: IEGD_KO_PATH if set, else repo-root/iegd.ko.
ORIGINAL_KO = Path(os.environ.get("IEGD_KO_PATH") or (REPO_ROOT / "iegd.ko"))
IEGD_DEVICE = os.environ.get("IEGD_IGT_DEVICE", "/dev/iegd")
SYS_PROTO = Path("/sys/module/iegd/parameters/proto")


def _driver_loaded() -> bool:
    return Path("/sys/module/iegd").exists()


def _unload_driver(timeout: float = 3.0) -> bool:
    """rmmod iegd if loaded; poll /sys/module until it clears. True on success."""
    if not _driver_loaded():
        return True
    subprocess.run(["rmmod", "iegd"], capture_output=True, text=True)
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline and _driver_loaded():
        time.sleep(0.1)
    return not _driver_loaded()


def _load_driver(ko: Path, params: Optional[List[str]] = None, timeout: float = 3.0):
    """insmod *ko* with optional module params; poll for /dev/iegd. Returns the proc."""
    proc = subprocess.run(
        ["insmod", str(ko), *(params or [])], capture_output=True, text=True
    )
    if proc.returncode == 0:
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline and not Path(IEGD_DEVICE).exists():
            time.sleep(0.1)
    return proc


def _restore_original_driver() -> None:
    """Unload whatever is loaded and reload the original driver (best-effort)."""
    _unload_driver()
    if ORIGINAL_KO.is_file():
        _load_driver(ORIGINAL_KO)


def _run_igt(binary: str, subtest: str, timeout: float = 300.0, extra_env: Optional[dict] = None):
    """Exec build/bin/<binary> --run-subtest <subtest>. Returns (exit, reason, out)."""
    binary_path = BIN_DIR / binary
    if not (binary_path.is_file() and os.access(binary_path, os.X_OK)):
        msg = (
            f"reason=IGT_BINARY_MISSING {binary_path} not found or not executable — "
            "build iegd-igt before running this harness"
        )
        print(msg, flush=True)
        return 77, "IGT_BINARY_MISSING", msg
    env = {**os.environ, "IEGD_IGT_DEVICE": IEGD_DEVICE}
    if extra_env:
        env.update(extra_env)
    proc = subprocess.run(
        [str(binary_path), "--run-subtest", subtest],
        capture_output=True,
        text=True,
        timeout=timeout,
        stdin=subprocess.DEVNULL,
        env=env,
    )
    out = (proc.stdout or "") + "\n" + (proc.stderr or "")
    reasons = re.findall(r"reason=([A-Z0-9_]+)", out)
    return proc.returncode, (reasons[-1] if reasons else ""), out


@unittest.skipUnless(
    _IS_ROOT,
    "reason=NOT_ROOT kernel-load tests need root (insmod/rmmod); rerun as root",
)
class KernelInitTests(KernelBundleMixin, unittest.TestCase):
    def _build_and_load(self, name: str, params: Optional[List[str]] = None) -> Path:
        """Build variant *name*, unload the live driver, insmod the variant .ko.

        Registers the original-driver restore as a cleanup before disturbing the
        live driver, so it runs even if a later assertion raises. Returns the
        built variant .ko path so callers can point IEGD_KO_PATH at it.
        """
        if not _have_kernel_headers():
            self.skipTest(f"reason=NO_KERNEL_HEADERS no {_kernel_headers_dir()}")
        if not ORIGINAL_KO.is_file():
            self.skipTest(f"reason=NO_ORIGINAL_KO cannot guarantee restore: {ORIGINAL_KO} absent")
        ok, tail, ko = _build_variant(self.bundles[name])
        if not ok:
            self.fail(f"reason=BUILD_FAILED make failed for {name}:\n{tail}")
        # Register restore first: from here on, the live driver is disturbed.
        self.addCleanup(_restore_original_driver)
        if not _unload_driver():
            self.fail("reason=RMMOD_FAILED could not unload live driver before insmod")
        proc = _load_driver(ko, params=params)
        if proc.returncode != 0 or not _driver_loaded():
            self.fail(f"reason=INSMOD_FAILED {name} (params={params}):\n{proc.stderr[-2000:]}")
        return ko

    # IEGD_DISPLAY / proto naming shared by the gate matrix and the clamp checks.
    _PROTO_NAME = {0: "HDMI", 1: "DP", 2: "DP/USB-C"}

    def _loadtime_proto_state(self, ko: Path, target: int) -> Tuple[str, Optional[int]]:
        """Reload *ko* with proto=<target>; classify the /sys readback.

        Pure-Python replacement for the former proto_gate_api C binary's
        loadtime_probe(): 'enabled' when the readback preserves *target* (a
        build-enabled proto), 'disabled' when it clamps to something else (a
        build-disabled proto), 'unknown' if the reload or the sysfs read failed.
        """
        if not _unload_driver():
            return "unknown", None
        proc = _load_driver(ko, params=[f"proto={target}"])
        if proc.returncode != 0 or not SYS_PROTO.exists():
            return "unknown", None
        try:
            sys_val = int(SYS_PROTO.read_text().strip())
        except (OSError, ValueError):
            return "unknown", None
        return ("enabled" if sys_val == target else "disabled"), sys_val

    def _assert_proto_gate_matrix(self, ko: Path) -> List[str]:
        """Reload each of HDMI/DP/USB-C against *ko* and verify the build gate.

        Pure-Python replacement for proto_gate_api.c's three checks:
          * enable_matrix   -- at least one protocol must stay enabled.
          * disabled_clamps -- a build-disabled protocol must clamp to a stable
                                enabled default (both-proto builds have none to check).
          * usbc_gate       -- USB-C tracks DP: enabled iff DP is enabled.
        Returns the list of gate problems found (empty == all gates correct).
        """
        problems: List[str] = []
        states = {proto: self._loadtime_proto_state(ko, proto) for proto in (0, 1, 2)}
        for proto, (state, sys_val) in states.items():
            print(f"gate: proto={self._PROTO_NAME[proto]:<8} state={state:<8} sys_val={sys_val}", flush=True)

        enabled = [p for p, (s, _) in states.items() if s == "enabled"]
        unknown = [p for p, (s, _) in states.items() if s == "unknown"]
        if not enabled:
            reason = "ENABLE_MATRIX_UNKNOWN" if unknown else "ENABLE_MATRIX_FAILED"
            problems.append(f"enable_matrix: reason={reason} no protocol is enabled in this build")

        disabled = [p for p, (s, _) in states.items() if s == "disabled"]
        if not disabled:
            print("gate: disabled_clamps skipped (both-proto build; nothing pruned)", flush=True)
        for proto in disabled:
            _, sys_val = states[proto]
            state2, sys_val2 = self._loadtime_proto_state(ko, sys_val) if sys_val is not None else ("unknown", None)
            if state2 != "enabled" or sys_val2 != sys_val:
                problems.append(
                    f"disabled_clamps: reason=GATE_LEAK proto={self._PROTO_NAME[proto]} clamped to "
                    f"{sys_val}, which is not a stable enabled default"
                )

        dp_state, _ = states[1]
        usbc_state, _ = states[2]
        if dp_state == "disabled" and usbc_state != "disabled":
            problems.append("usbc_gate: reason=USBC_GATE_FAILED DP disabled but USB-C was not gated")
        elif dp_state == "enabled" and usbc_state != "enabled":
            problems.append("usbc_gate: reason=USBC_GATE_FAILED DP enabled but USB-C did not stay enabled")
        return problems

    def _declared_connected_protocols(self) -> Dict[int, str]:
        """proto -> its port token, for every display declared in IEGD_DISPLAY."""
        env = os.environ.get("IEGD_DISPLAY", "")
        if not env or env.strip().upper() in ("NONE", "NULL"):
            return {}
        declared: Dict[int, str] = {}
        for tok in env.split(","):
            tok = tok.strip()
            name, _, port = tok.partition(":")
            proto = self._PROTO_ALIASES.get(name.strip().upper())
            if proto is not None:
                declared[proto] = port.strip() or "0"
        return declared

    def _proto_enabled_in_build(self, proto: int, flags: Dict[str, int]) -> bool:
        """True if *proto* is compiled in per the variant's .config flags."""
        return bool(flags["hdmi"]) if proto == 0 else bool(flags["dp"])  # DP/USB-C share the dp flag

    # --- per-variant functional gating + render ----------------------------
    def _check_variant(self, name: str) -> None:
        flags = _bundle_flags(self.bundles[name])
        ko = self._build_and_load(name)

        problems = self._assert_proto_gate_matrix(ko)
        notes: List[str] = [f"gate_matrix: {'PASS' if not problems else 'FAIL'}"]
        # Gate probing left the module on whatever proto it last reloaded with;
        # restore the variant's default params before the render/bring-up checks.
        reload_ok = _unload_driver()
        if not reload_ok:
            problems.append("variant_reload: reason=UNLOAD_FAILED could not unload driver after gate-matrix probing")
        else:
            load_proc = _load_driver(ko)
            if load_proc.returncode != 0:
                reload_ok = False
                problems.append(
                    f"variant_reload: reason=LOAD_FAILED insmod {ko.name} exit {load_proc.returncode}: "
                    f"{(load_proc.stderr or '').strip()}"
                )

        # Restrict IEGD_DISPLAY to protocols both connected and build-enabled here,
        # since the C binaries re-read it themselves and would otherwise sweep
        # every declared display regardless of this variant.
        declared = self._declared_connected_protocols()
        runnable = {p: port for p, port in declared.items() if self._proto_enabled_in_build(p, flags)}
        if not reload_ok:
            # Driver state after a failed unload/reload is unreliable — skip render/bring-up
            # checks rather than let them fail with misleading errors of their own.
            notes.append("render/bring-up: skipped (variant reload did not complete)")
        elif runnable:
            restricted_display = ",".join(f"{self._PROTO_NAME[p].split('/')[0]}:{port}" for p, port in runnable.items())
            render_env = {"IEGD_KO_PATH": str(ko), "IEGD_DISPLAY": restricted_display}
            rcode, rreason, _ = _run_igt(
                "page_flip_api", "subtest_06_page_flip_render_verify", extra_env=render_env
            )
            if rcode not in (0, 77):
                problems.append(f"page_flip render: reason=RENDER_FAILED exit {rcode} reason={rreason or '-'}")
            else:
                notes.append(
                    f"page_flip render: exit {rcode} reason={rreason or '-'} (IEGD_DISPLAY={restricted_display!r})"
                )

            # Same runnable-restricted IEGD_DISPLAY, so an unrelated declared display never surfaces a false DISPLAY_DOWN note.
            for s in ("subtest_02_loadtime_proto_bringup",
                      "subtest_04_loadtime_resolution_sweep",
                      "subtest_05_loadtime_fb_tiling_sweep",
                      "subtest_15_loadtime_flip_basic"):
                c, r, _ = _run_igt("display_initialization", s, extra_env=render_env)
                if c not in (0, 77):
                    problems.append(f"display_initialization@{s}: reason={r or 'FAILED'} exit {c}")
                else:
                    notes.append(f"display_initialization@{s}: exit {c} reason={r or '-'}")
        else:
            declared_names = [self._PROTO_NAME[p] for p in declared] or ["none"]
            notes.append(
                f"render/bring-up: no connected proto enabled in this build "
                f"(declared={declared_names}, IEGD_DISPLAY={os.environ.get('IEGD_DISPLAY', '')!r}) -> skipped"
            )
        for note in notes:
            print(f"note: {note}")
        self.assertEqual(problems, [], "; ".join(problems))

    def subtest_28_both_variant_gating(self) -> None:
        """@brief root: both-proto .ko loads; enable_matrix/usbc gates pass, disabled_clamps SKIPs (nothing pruned)."""
        self._check_variant("both")

    def subtest_29_dp_only_variant_gating(self) -> None:
        """@brief root: dp-only .ko loads; HDMI is pruned, so insmod proto=HDMI must clamp to the DP default."""
        self._check_variant("dp_only")

    def subtest_30_hdmi_only_variant_gating(self) -> None:
        """@brief root: hdmi-only .ko loads; DP is pruned, so insmod proto=DP must clamp to the HDMI default."""
        self._check_variant("hdmi_only")

    # --- F7/F8 insmod proto-param clamp ------------------------------------
    # device.c:194 clamps iegd_proto at device bring-up:
    #   F7  proto > IEGD_PROTO_MAX        -> build default
    #   F8  proto valid but disabled here -> build default
    # The clamp only runs once a device binds; SKIP if no device is present.
    def _default_proto(self, flags: Dict[str, int]) -> int:
        return 0 if flags["hdmi"] else 1  # HDMI=0 if enabled, else DP=1

    def _assert_proto_clamped(self, name: str, insmod_proto: int) -> None:
        flags = _bundle_flags(self.bundles[name])
        ko = self._build_and_load(name, params=[f"proto={insmod_proto}"])
        if not Path(IEGD_DEVICE).exists():
            self.skipTest("reason=NO_DEVICE_BOUND clamp runs at device bring-up; no device present")
        if not SYS_PROTO.exists():
            self.skipTest("reason=NO_PROTO_SYSFS /sys/module/iegd/parameters/proto absent")
        actual = int(SYS_PROTO.read_text().strip())
        expected = self._default_proto(flags)
        print(
            f"variant={name:<9} config flags={flags} insmod_proto={insmod_proto} "
            f"sys_proto={actual} expected_default={expected}",
            flush=True,
        )
        self.assertEqual(
            actual,
            expected,
            f"reason=CLAMP_FAILED proto={insmod_proto} clamped to {actual}, expected default {expected}",
        )
        self._render_verify_if_connected(expected, ko)

    # IEGD_DISPLAY is "proto[:port][,proto[:port]...]"; mirrors the C-side
    # display_declared()/proto_token_to_enum() alias table in iegd_igt_lib.c.
    # _PROTO_NAME is shared with _assert_proto_gate_matrix() above.
    _PROTO_ALIASES = {
        "HDMI": 0,
        "DP": 1,
        "USBC": 2, "USB-C": 2, "DP_USBC": 2, "DP-USBC": 2, "TYPEC": 2, "TYPE-C": 2,
    }

    def _proto_declared_connected(self, proto: int) -> bool:
        env = os.environ.get("IEGD_DISPLAY", "")
        if not env or env.strip().upper() in ("NONE", "NULL"):
            return False
        for tok in env.split(","):
            name = tok.split(":", 1)[0].strip().upper()
            if self._PROTO_ALIASES.get(name) == proto:
                return True
        return False

    def _render_verify_if_connected(self, proto: int, ko: Path) -> None:
        """After a clamp, render-verify the default proto iff it's actually wired up."""
        proto_name = self._PROTO_NAME.get(proto, str(proto))
        if not self._proto_declared_connected(proto):
            print(
                f"default-proto render check: {proto_name} not declared connected "
                f"(IEGD_DISPLAY={os.environ.get('IEGD_DISPLAY', '')!r}) -> skipped",
                flush=True,
            )
            return
        rcode, rreason, _ = _run_igt(
            "page_flip_api", "subtest_06_page_flip_render_verify", extra_env={"IEGD_KO_PATH": str(ko)}
        )
        print(
            f"default-proto render check: {proto_name} declared connected -> "
            f"exit={rcode} reason={rreason or '-'}",
            flush=True,
        )
        self.assertIn(
            rcode,
            (0, 77),
            f"reason=DEFAULT_PROTO_RENDER_FAILED clamped default {proto_name} declared "
            f"connected but render_verify failed (exit={rcode} reason={rreason or '-'})",
        )

    def subtest_31_clamp_out_of_range_both(self) -> None:  # F7
        self._assert_proto_clamped("both", 99)

    def subtest_32_clamp_out_of_range_dp_only(self) -> None:  # F7
        self._assert_proto_clamped("dp_only", 99)

    def subtest_33_clamp_out_of_range_hdmi_only(self) -> None:  # F7
        self._assert_proto_clamped("hdmi_only", 99)

    def subtest_34_clamp_disabled_proto_dp_only(self) -> None:  # F8: HDMI(0) off here
        self._assert_proto_clamped("dp_only", 0)

    def subtest_35_clamp_disabled_proto_hdmi_only(self) -> None:  # F8: DP(1) off here
        self._assert_proto_clamped("hdmi_only", 1)


# ---------------------------------------------------------------------------
# IGT runner adapter — run-tests.sh execs build/bin/configurator:
#   --list-subtests       -> one "<Class>.<method>" per line
#   --run-subtest <name>  -> exit 0=pass, 77=skip, 1=fail; "reason=<CODE>"
#
# Subtests use the `subtest_NN_*` prefix, so every loader overrides unittest's
# default "test" prefix via the shared _loader() factory.
# ---------------------------------------------------------------------------
_SUBTEST_PREFIX = "subtest"


def _loader() -> unittest.TestLoader:
    loader = unittest.TestLoader()
    loader.testMethodPrefix = _SUBTEST_PREFIX
    return loader


def _iter_tests(suite):
    for item in suite:
        if isinstance(item, unittest.TestSuite):
            yield from _iter_tests(item)
        else:
            yield item


def _subtest_key(name: str) -> Tuple[int, str]:
    """Sort key: subtest_NN number first, name second.

    Orders the 36 entries 1..36 by their `subtest_NN_` number so listing,
    execution, and the inventory table share one sequence and the `##` column
    equals the subtest number.  Numbers are unique across classes; the name is
    a stable secondary key only.
    """
    method = name.rsplit(".", 1)[-1]
    match = re.search(r"subtest_(\d+)", method)
    return (int(match.group(1)) if match else 0, name)


def _all_subtests() -> List[str]:
    suite = _loader().loadTestsFromModule(sys.modules[__name__])
    names = [f"{t.__class__.__name__}.{t._testMethodName}" for t in _iter_tests(suite)]
    return sorted(names, key=_subtest_key)


def _extract_reason(messages: List[str], default: str) -> str:
    """Pull a `reason=<CODE>` token from a skip/failure message, else *default*.

    Subtests embed an UPPER_SNAKE reason code in their skip/fail message so the
    IGT runner surfaces a specific cause instead of a generic SKIPPED/FAILED.
    """
    for msg in messages:
        match = re.search(r"reason=([A-Z0-9_]+)", msg or "")
        if match:
            return match.group(1)
    return default


# Cumulative, append-only record of *why* each subtest passed/failed/skipped —
# read the actual outcome from unittest itself (docstring on pass, real
# assertion/skip message otherwise) instead of hardcoding rationale elsewhere.
RESULTS_LOG = IGT_ROOT / "results" / "configurator" / "subtest_results.log"


def _log_subtest_result(name: str, status: str, reason: str) -> None:
    RESULTS_LOG.parent.mkdir(parents=True, exist_ok=True)
    ts = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    with RESULTS_LOG.open("a", encoding="utf-8") as f:
        f.write(f"{ts} {name} {status} reason={reason}\n")


def _test_brief(name: str) -> str:
    """First line of the subtest's @brief docstring, or 'OK' if it has none.

    Resolves by name (Class.method) rather than an already-run suite/test
    instance, since re-iterating a spent TestSuite is unreliable.
    """
    class_name, _, method_name = name.rpartition(".")
    cls = getattr(sys.modules[__name__], class_name, None)
    doc = getattr(getattr(cls, method_name, None), "__doc__", None)
    if not doc:
        return "OK"
    first_line = doc.strip().splitlines()[0].strip()
    if first_line.startswith("@brief "):
        first_line = first_line[len("@brief "):]
    return first_line.strip() or "OK"


def _run_subtest(name: str) -> int:
    suite = _loader().loadTestsFromName(name, sys.modules[__name__])
    subtest_name = name.rsplit(".", 1)[-1]
    # Print the test id + @brief docstring ourselves, mirroring unittest's own
    # description line, so the log stays legible without its "ok"/"OK" boilerplate.
    tests = list(_iter_tests(suite))
    if tests:
        print(str(tests[0]))
        doc = tests[0].shortDescription()
        if doc:
            print(doc)
    start = time.monotonic()
    # unittest's own "ok"/"Ran N tests"/"OK" boilerplate is redundant with the
    # "Subtest ...: SUCCESS/FAIL/SKIP" line below (matches the C igt format), so
    # it's captured to a throwaway buffer instead of the log. Diagnostics still
    # come from result.failures/errors/skipped below, not this stream.
    result = unittest.TextTestRunner(stream=io.StringIO(), verbosity=2).run(suite)
    elapsed = time.monotonic() - start
    plural = "" if result.testsRun == 1 else "s"
    print(f"Ran {result.testsRun} test{plural} in {elapsed:.3f}s", flush=True)
    if result.skipped and not (result.failures or result.errors):
        reason = _extract_reason([r for _, r in result.skipped], "SKIPPED")
        print(f"reason={reason}")
        print(f"Subtest {subtest_name}: SKIP ({elapsed:.3f}s)", flush=True)
        _log_subtest_result(name, "SKIP", reason)
        return 77
    if not result.wasSuccessful():
        msgs = [m for _, m in result.failures] + [m for _, m in result.errors]
        reason = _extract_reason(msgs, "FAILED")
        print(f"reason={reason}")
        # Failure detail is the real assertion message, not a hardcoded string.
        detail = (msgs[0] or reason).strip().splitlines()[-1] if msgs else reason
        print(f"Subtest {subtest_name}: FAIL ({elapsed:.3f}s)", flush=True)
        _log_subtest_result(name, "FAIL", f"{reason}: {detail}")
        return 1
    print(f"Subtest {subtest_name}: SUCCESS ({elapsed:.3f}s)", flush=True)
    _log_subtest_result(name, "PASS", _test_brief(name))
    return 0


def main() -> int:
    argv = sys.argv[1:]
    if argv[:1] == ["--list-subtests"]:
        print("\n".join(_all_subtests()))
        return 0
    if argv[:1] == ["--run-subtest"]:
        if len(argv) < 2:
            print("reason=BAD_ARGS\nerror: --run-subtest requires a name", file=sys.stderr)
            return 1
        return _run_subtest(argv[1])
    # standalone dev mode: full unittest CLI (-v, -k, ...) with the subtest_ prefix.
    unittest.main(testLoader=_loader())
    return 0  # unreachable


if __name__ == "__main__":
    sys.exit(main())
