#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
#
# gen-gist-report.py — generate a Markdown Gist report from IGT results.json
#
# Reads results.json produced by run-tests.sh, inlines per-test logs for
# failures, and writes a GitHub-flavoured Markdown file suitable for upload
# to a Gist (which GitHub renders natively).
#
# Usage:
#   python3 gen-gist-report.py <results.json> <output.md> [--redact-env VAR]
#
#   <results.json>  path to the IGT results JSON file
#   <output.md>     path to write the Markdown report
#   --redact-env V  read the secret from environment variable V and replace
#                   every occurrence of its value in the output with ***.
#                   Prefer this over --redact to keep secrets out of argv.
#   --redact <s>    replace every occurrence of <s> in the output with ***
#                   (may be repeated; use --redact-env for secrets)

import argparse
import html
import json
import os
import sys


def load_results(json_path):
    try:
        with open(json_path, encoding='utf-8', errors='replace') as f:
            return json.load(f)
    except (json.JSONDecodeError, OSError) as e:
        print(f'WARNING: could not read {json_path}: {e}', file=sys.stderr)
        return {
            'summary': {'fail': 1},
            'results': [{
                'binary': 'parse-error',
                'subtest': 'load',
                'status': 'fail',
                'elapsed_ms': 0,
                'log': '',
            }],
        }


def read_log(log_abs):
    if not log_abs or not os.path.exists(log_abs):
        return '*(log not found)*'
    try:
        with open(log_abs, encoding='utf-8', errors='replace') as f:
            return f.read()
    except OSError as e:
        return f'*(could not read log: {e})*'


def generate(data, result_dir, redact_values):
    summary = data.get('summary', {})
    results = data.get('results', [])

    fail_count = summary.get('fail', 0)
    overall_icon = '❌' if fail_count > 0 else '✅'

    lines = []
    lines.append(f'# {overall_icon} IEGD IGT Test Report')
    lines.append('')
    lines.append(f'**Run:** {summary.get("timestamp", "—")}  ')
    lines.append(f'**Device:** `{summary.get("device", "—")}`')
    lines.append('')
    lines.append('| Total | Pass | Fail | Skip |')
    lines.append('|------:|-----:|-----:|-----:|')
    lines.append(
        f'| {summary.get("total", 0)}'
        f' | {summary.get("pass", 0)}'
        f' | {summary.get("fail", 0)}'
        f' | {summary.get("skip", 0)} |'
    )
    lines.append('')
    # Use the same default as the results table below so entries with a missing
    # 'status' field are consistently treated as failures in both places.
    failures = [r for r in results if r.get('status', 'fail') == 'fail']
    if failures:
        lines.append('')
        lines.append('## Failure Logs')
        lines.append('')
        for r in failures:
            log_rel = r.get('log', '')
            # Sanitize log_rel: reject absolute paths and any path component
            # that would escape result_dir (e.g. '..') to prevent reading
            # arbitrary files from a malicious or corrupted results.json.
            log_abs = ''
            if log_rel:
                norm = os.path.normpath(log_rel)
                if not os.path.isabs(norm) and not norm.startswith('..'):
                    candidate = os.path.join(result_dir, norm)
                    # Use realpath() (resolves symlinks) rather than abspath()
                    # so a symlinked path component cannot escape result_dir.
                    real_candidate = os.path.realpath(candidate)
                    real_base = os.path.realpath(result_dir)
                    if real_candidate.startswith(real_base + os.sep):
                        log_abs = candidate
            log_content = read_log(log_abs)
            label = html.escape(f'{r.get("binary", "")}@{r.get("subtest", "")}')
            lines.append('<details>')
            lines.append(f'<summary><code>{label}</code></summary>')
            lines.append('')
            lines.append('<pre><code>')
            lines.append(html.escape(log_content))
            lines.append('</code></pre>')
            lines.append('</details>')
            lines.append('')

    # The full results table is long (one row per subtest), so it goes after
    # the failure logs: failures are what the reader opened the report for.
    table = ['## Results', '']
    table.append('| # | Test | Subtest | Status | Time |')
    table.append('|--:|------|---------|--------|-----:|')
    for i, r in enumerate(results, 1):
        status = r.get('status', 'fail')
        icon = {'success': '✅', 'skip': '⏭️'}.get(status, '❌')
        elapsed = f'{r.get("elapsed_ms", 0) / 1000:.3f}s'
        table.append(
            f'| {i} | `{r.get("binary", "")}` | `{r.get("subtest", "")}`'
            f' | {icon} {status} | {elapsed} |'
        )
    lines.append('')
    lines.extend(table)

    md = '\n'.join(lines) + '\n'

    for secret in redact_values:
        if secret:
            md = md.replace(secret, '***')

    return md


def main():
    parser = argparse.ArgumentParser(
        description='Generate a Markdown Gist report from IGT results.json')
    parser.add_argument('json_file', help='Path to results.json')
    parser.add_argument('output_md', help='Path to write the Markdown report')
    parser.add_argument('--redact', metavar='SECRET', action='append',
                        default=[], help='String to redact from output (repeatable)')
    parser.add_argument('--redact-env', metavar='VAR', action='append',
                        default=[],
                        help='Read secret from env var VAR and redact its value '
                             '(keeps secrets out of argv)')
    args = parser.parse_args()

    redact_values = list(args.redact)
    for var in args.redact_env:
        val = os.environ.get(var, '')
        if val:
            redact_values.append(val)

    if not os.path.exists(args.json_file):
        print(f'ERROR: results.json not found: {args.json_file}', file=sys.stderr)
        sys.exit(1)

    data = load_results(args.json_file)
    result_dir = os.path.dirname(os.path.abspath(args.json_file))
    md = generate(data, result_dir, redact_values)

    os.makedirs(os.path.dirname(os.path.abspath(args.output_md)), exist_ok=True)
    with open(args.output_md, 'w', encoding='utf-8') as f:
        f.write(md)

    summary = data.get('summary', {})
    print(
        f'Gist report written to {args.output_md} '
        f'(total={summary.get("total",0)} pass={summary.get("pass",0)} '
        f'fail={summary.get("fail",0)} skip={summary.get("skip",0)})'
    )


if __name__ == '__main__':
    main()
