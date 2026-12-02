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

Options come from the top-level `Kconfig`:
  - Every `config` symbol with a prompt becomes an option on the page; its
    prompt is the label and its help text the description (the first paragraph
    is the description, later paragraphs are shown as extra detail).
  - `depends on` is honored: an option whose dependencies are not met is greyed
    out on the page and written as "not set" in the bundle's `.config`.
  - A prompt of the form `bool "X" if Y` means at least one of X and Y must stay
    enabled (HDMI if DP), and the page and server enforce that.
  - `# iegd-require-one-of: Y` inside the block of X means the same, but leaves
    both options independently selectable (TGL and PTL). Kconfig cannot tie two
    such options together, so in `make menuconfig` both can be switched off; the
    `Makefile` then rejects the configuration, while the page and server refuse
    to generate a bundle without one of them.
  - Promptless symbols are not shown; they keep their default.
  - The Kconfig is re-read on every request, so no restart is needed.

Adding an option needs no change to `server.py`: add a `config` block to
`Kconfig`. To have the bundle physically drop source files when the option is
disabled, list them in a comment inside the block (Kconfig tools ignore it):

    config IEGD_ENABLE_FOO
        bool "Foo feature"
        default y
        depends on IEGD_ENABLE_RENDER
        # iegd-prune: hal/foo.c hal/foo.h
        help
          One-paragraph description shown on the page.

Files that depend on a pruned option go with it: disabling Rendering also
removes the files of every option that `depends on` it. Without an
`# iegd-prune:` line the option is build-gated only (it is recorded in `.config`
and nothing is removed). The page shows the number of code lines (blank lines
and comments excluded, as cloc counts them) each pruned option saves.

Only `bool` symbols with `prompt`, `default y|n`, `depends on`, `help` and menus
are understood; other Kconfig constructs (`select`, `choice`, `if`, `source`,
...) are rejected with an error rather than ignored. The `Makefile` still has to
map a new symbol to its `-DIEGD_ENABLE_*` flag and source filtering for the
option to affect the build.

Build configuration:
  - The bundle `Makefile` is not modified. Each bundle ships a `.config` and
    `defconfig` generated from the selection, so building it does not need the
    Kconfig `conf` tool.
  - The bundle `Kconfig` is rewritten so that the symbol of each option that
    removed files has no prompt and is forced off (and, when only one of an
    "at least one" pair remains, that option is forced on). `make menuconfig`
    cannot re-enable pruned code. Options that remove no files stay selectable.
  - Platforms: PTL/WCL and Tiger Lake are independent options, and both have an
    `# iegd-prune:` line, so deselecting one removes that platform's backend
    sources and register headers. At least one must stay enabled (see
    `# iegd-require-one-of:` above); a bundle that ships one platform has it
    forced on.

Generated output:
  - `tools/configurator/output/*.tar.gz`
  - `CUSTOMER_BUNDLE.md` inside each archive
  - `tools/configurator/selection.json` inside each archive

Implementation notes:
  - Uses only Python 3 standard library modules.
  - Does not require external packages or an internet connection.