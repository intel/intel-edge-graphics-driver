<!-- SPDX-License-Identifier: MIT -->
<!-- SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation -->

IEGD Customer Bundle Configurator

This tool serves a local HTML5 page that lets customers choose which IEGD
components they want in their source delivery and then generates a `.tar.gz`
bundle from the current repository.

Run:
  make configurator

`make configurator` starts the local server and attempts to open the default
browser at `http://127.0.0.1:8000`.

Or run directly:
  python3 tools/configurator/server.py --host 127.0.0.1 --port 8000

Open:
  http://127.0.0.1:8000

Current component behavior:
  - DP: physically pruned from the bundle by removing `hal/display_dp.c`,
    `hal/display_dp.h`, then baking generated `Makefile` configuration for
    no-DP builds.
  - HDMI: physically pruned from the bundle by removing
    `hal/display_hdmi.c`, then baking generated `Makefile` configuration for
    no-HDMI builds.

Generated output:
  - `tools/configurator/output/*.tar.gz`
  - `CUSTOMER_BUNDLE.md` inside each archive
  - `tools/configurator/selection.json` inside each archive

Implementation notes:
  - Uses only Python 3 standard library modules.
  - Does not require external packages or an internet connection.