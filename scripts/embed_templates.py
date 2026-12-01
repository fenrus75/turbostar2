#!/usr/bin/env python3
"""Embed project template files as static byte arrays in a C++ header file.

Usage: embed_templates.py <templates_dir> <output_header>
"""

import os
import sys


def embed_templates(templates_dir: str, output_file: str) -> None:
    template_files = []

    for root, dirs, files in os.walk(templates_dir):
        dirs.sort()
        files.sort()
        for f in files:
            if f.endswith('~') or f.startswith('.#'):
                continue
            full_path = os.path.join(root, f)
            rel_path = os.path.relpath(full_path, templates_dir)
            template_files.append((rel_path, full_path))
    template_files.sort(key=lambda x: x[0])

    with open(output_file, 'w') as out:
        out.write('// Auto-generated from templates/ directory — do not edit\n')
        out.write('#pragma once\n')
        out.write('#include <string_view>\n')
        out.write('#include <cstddef>\n\n')
        out.write('struct embedded_template_file {\n')
        out.write('    std::string_view relative_path;\n')
        out.write('    const char *content;\n')
        out.write('    size_t size;\n')
        out.write('};\n\n')

        var_names = []
        for idx, (rel_path, full_path) in enumerate(template_files):
            with open(full_path, 'rb') as f:
                data = f.read()
            var_name = f'template_file_data_{idx}'
            var_names.append((rel_path, var_name, len(data)))

            out.write(f'static const char {var_name}[] = {{\n')
            for i, byte in enumerate(data):
                val = f'char(0x{byte:02x})' if byte >= 0x80 else f'0x{byte:02x}'
                out.write(f'{val},')
                if (i + 1) % 16 == 0:
                    out.write('\n')
            out.write('0x00\n};\n\n')

        out.write('static const embedded_template_file EMBEDDED_TEMPLATES[] = {\n')
        for rel_path, var_name, size in var_names:
            out.write(f'    {{ "{rel_path}", {var_name}, {size} }},\n')
        out.write('};\n\n')
        out.write(f'static const size_t EMBEDDED_TEMPLATES_COUNT = {len(var_names)};\n')

    # Keep docs/systemverilog-agents.md automatically synced with templates/systemverilog/AGENTS.md
    # so the GitHub Pages website serves a same-origin copy (no-op when already identical).
    sv_agents_src = os.path.join(templates_dir, 'systemverilog', 'AGENTS.md')
    docs_dir = os.path.normpath(os.path.join(templates_dir, '..', 'docs'))
    sv_agents_dst = os.path.join(docs_dir, 'systemverilog-agents.md')
    if os.path.isfile(sv_agents_src) and os.path.isdir(docs_dir):
        try:
            with open(sv_agents_src, 'rb') as sf:
                src_bytes = sf.read()
            dst_bytes = None
            if os.path.isfile(sv_agents_dst):
                with open(sv_agents_dst, 'rb') as df:
                    dst_bytes = df.read()
            if dst_bytes != src_bytes:
                with open(sv_agents_dst, 'wb') as df:
                    df.write(src_bytes)
        except OSError:
            # Ignore read-only source trees (e.g. packaged distro builds)
            pass


if __name__ == '__main__':
    if len(sys.argv) != 3:
        print(f'Usage: {sys.argv[0]} <templates_dir> <output_header>', file=sys.stderr)
        sys.exit(1)
    embed_templates(sys.argv[1], sys.argv[2])
