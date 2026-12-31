#!/usr/bin/env bash
set -euo pipefail

GRAPH_DIR="${1:-/tmp/ocamlmc_graphs}"
MODE="${2:-html}" # html | svg | png | pdf | ascii

usage() {
  cat <<EOF
Usage: $(basename "$0") [graph_dir] [mode]

Modes:
  html   (default) Generate self-contained SVG + interactive index.html gallery
         (uses Graphviz 'dot' if installed, otherwise built-in pure-SVG renderer)
  svg    Render all .dot files to .svg (requires Graphviz 'dot' or built-in renderer)
  png    Render all .dot files to .png (requires Graphviz 'dot')
  pdf    Render all .dot files to .pdf (requires Graphviz 'dot')
  ascii  Print a concise ASCII summary of all execution graphs in the terminal
EOF
}

if [[ "$GRAPH_DIR" == "-h" || "$GRAPH_DIR" == "--help" ]]; then
  usage
  exit 0
fi

if [[ ! -d "$GRAPH_DIR" ]]; then
  echo "[visualize_graphs] directory not found: $GRAPH_DIR" >&2
  echo "Run ocamlmc with --debug or --graph-dir <dir> first." >&2
  exit 1
fi

shopt -s nullglob
DOT_FILES=("$GRAPH_DIR"/*.dot)
shopt -u nullglob

if [[ ${#DOT_FILES[@]} -eq 0 ]]; then
  echo "[visualize_graphs] no .dot files found in $GRAPH_DIR" >&2
  exit 1
fi

if [[ "$MODE" == "png" || "$MODE" == "pdf" ]]; then
  if ! command -v dot >/dev/null 2>&1; then
    echo "[visualize_graphs] Graphviz 'dot' is required for $MODE output (e.g. brew install graphviz)" >&2
    exit 1
  fi
  for f in "${DOT_FILES[@]}"; do
    out="${f%.dot}.${MODE}"
    dot -T"$MODE" "$f" -o "$out"
  done
  echo "[visualize_graphs] Rendered ${#DOT_FILES[@]} graphs to $MODE in $GRAPH_DIR"
  exit 0
fi

if [[ "$MODE" == "svg" ]] && command -v dot >/dev/null 2>&1; then
  for f in "${DOT_FILES[@]}"; do
    dot -Tsvg "$f" -o "${f%.dot}.svg"
  done
  echo "[visualize_graphs] Rendered ${#DOT_FILES[@]} graphs to SVG (via dot) in $GRAPH_DIR"
  exit 0
fi

# Pure Python renderer (zero external deps): supports --ascii, standalone SVGs,
# and an interactive index.html gallery even when Graphviz 'dot' is not installed.
python3 - "$GRAPH_DIR" "$MODE" <<'PYEOF'
import html
import os
import re
import subprocess
import shutil
import sys

graph_dir = sys.argv[1]
mode = sys.argv[2]

dot_files = sorted(
    f for f in os.listdir(graph_dir) if f.endswith(".dot")
)

NODE_RE = re.compile(
    r'n(\d+)\s*\[label="([^"]+)"(?:[^]]*fillcolor="([^"]+)")?(?:[^]]*color="([^"]+)")?'
)
EDGE_RE = re.compile(
    r'n(\d+)\s*->\s*n(\d+)\s*\[label="([^"]+)"(?:[^]]*color="([^"]+)")?'
)
TITLE_RE = re.compile(r'label="([^"]+)"')
DOM_RE = re.compile(r'^\((\d+),(\d+)\)\s+(\w+)(?:\\n(.*))?$')

def parse_dot(path):
    with open(path, "r") as f:
        text = f.read()
    title = os.path.basename(path)
    for line in text.splitlines():
        if line.strip().startswith("label="):
            m = TITLE_RE.search(line)
            if m:
                title = m.group(1)
                break
    nodes = {}
    edges = []
    for line in text.splitlines():
        s = line.strip()
        if "->" in s:
            m = EDGE_RE.search(s)
            if m:
                edges.append((int(m.group(1)), int(m.group(2)), m.group(3), m.group(4) or "#333"))
        elif s.startswith("n") and "[label=" in s:
            m = NODE_RE.search(s)
            if m:
                nid = int(m.group(1))
                raw_lbl = m.group(2)
                fill = m.group(3) or "#f2f3f4"
                border = m.group(4) or "#2c3e50"
                dm = DOM_RE.match(raw_lbl)
                if dm:
                    dom, po, kind, rest = int(dm.group(1)), int(dm.group(2)), dm.group(3), dm.group(4) or ""
                else:
                    dom, po, kind, rest = -1, -1, raw_lbl, ""
                nodes[nid] = {
                    "id": nid, "dom": dom, "po": po, "kind": kind,
                    "rest": rest, "fill": fill, "border": border,
                    "revisited": "[revisited]" in raw_lbl,
                }
    return title, nodes, edges

if mode == "ascii":
    for fname in dot_files:
        title, nodes, edges = parse_dot(os.path.join(graph_dir, fname))
        print("=" * 72)
        print(f"{title}  [{fname}]")
        print("-" * 72)
        doms = sorted(set(n["dom"] for n in nodes.values() if n["dom"] >= 0))
        for d in doms:
            evs = sorted((n for n in nodes.values() if n["dom"] == d), key=lambda x: x["po"])
            print(f"  Domain {d}:")
            for n in evs:
                rev = " *" if n["revisited"] else ""
                print(f"    n{n['id']:<3d} ({d},{n['po']}) {n['kind']:<7s} {n['rest']}{rev}")
        non_po = [e for e in edges if e[2] != "po"]
        if non_po:
            print("  Edges (rf / co / causal):")
            for u, v, lbl, _ in non_po:
                print(f"    n{u} --{lbl}--> n{v}")
    sys.exit(0)

has_dot = shutil.which("dot") is not None

def render_builtin_svg(title, nodes, edges):
    doms = sorted(set(n["dom"] for n in nodes.values() if n["dom"] >= 0))
    col_w = 220
    row_h = 68
    pad_x = 40
    pad_y = 95
    node_w = 170
    node_h = 44

    pos = {}
    max_rows = 0
    for ci, d in enumerate(doms):
        evs = sorted((n for n in nodes.values() if n["dom"] == d), key=lambda x: x["po"])
        max_rows = max(max_rows, len(evs))
        cx = pad_x + ci * col_w + node_w // 2
        for ri, n in enumerate(evs):
            cy = pad_y + ri * row_h + node_h // 2
            pos[n["id"]] = (cx, cy)

    width = max(460, pad_x * 2 + max(1, len(doms)) * col_w)
    height = max(220, pad_y + max(1, max_rows) * row_h + 40)
    if 0 in nodes:
        pos[0] = (width // 2, 52)

    out = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{width}" height="{height}" viewBox="0 0 {width} {height}" style="background:#fff;font-family:Helvetica,Arial,sans-serif">',
        '<defs>',
        '<marker id="arr-po" markerWidth="8" markerHeight="6" refX="7" refY="3" orient="auto"><polygon points="0 0,8 3,0 6" fill="#2c3e50"/></marker>',
        '<marker id="arr-rf" markerWidth="8" markerHeight="6" refX="7" refY="3" orient="auto"><polygon points="0 0,8 3,0 6" fill="#27ae60"/></marker>',
        '<marker id="arr-co" markerWidth="8" markerHeight="6" refX="7" refY="3" orient="auto"><polygon points="0 0,8 3,0 6" fill="#e74c3c"/></marker>',
        '<marker id="arr-c"  markerWidth="8" markerHeight="6" refX="7" refY="3" orient="auto"><polygon points="0 0,8 3,0 6" fill="#2980b9"/></marker>',
        '</defs>',
        f'<text x="{width//2}" y="22" text-anchor="middle" font-size="13" font-weight="bold" fill="#222">{html.escape(title)}</text>',
    ]

    # Domain column boxes
    for ci, d in enumerate(doms):
        x = pad_x + ci * col_w - 12
        y = pad_y - 24
        h = max(1, max_rows) * row_h + 24
        out.append(f'<rect x="{x}" y="{y}" width="{node_w+24}" height="{h}" rx="8" fill="#fafafa" stroke="#bdc3c7" stroke-dasharray="5,3"/>')
        out.append(f'<text x="{x + (node_w+24)//2}" y="{y + 16}" text-anchor="middle" font-size="11" font-weight="bold" fill="#555">Domain {d}</text>')

    # Edges
    for u, v, lbl, color in edges:
        if u not in pos or v not in pos:
            continue
        x1, y1 = pos[u]
        x2, y2 = pos[v]
        if lbl == "po":
            out.append(f'<line x1="{x1}" y1="{y1+node_h//2}" x2="{x2}" y2="{y2-node_h//2}" stroke="#2c3e50" stroke-width="1.3" marker-end="url(#arr-po)"/>')
        else:
            mk = "arr-rf" if lbl == "rf" else ("arr-co" if lbl == "co" else "arr-c")
            dash = ' stroke-dasharray="4,3"' if lbl in ("spawn", "wake") else ""
            # Curved bezier so cross-domain & same-domain rf/co edges stay legible
            dx = (x2 - x1)
            bend = 35 if dx == 0 else (18 if dx > 0 else -18)
            mx = (x1 + x2) / 2 + bend
            my = (y1 + y2) / 2
            out.append(f'<path d="M {x1} {y1} Q {mx:.1f} {my:.1f} {x2} {y2}" fill="none" stroke="{color}" stroke-width="1.5"{dash} marker-end="url(#{mk})"/>')
            out.append(f'<text x="{mx:.1f}" y="{my:.1f}" font-size="9" font-weight="bold" fill="{color}">{html.escape(lbl)}</text>')

    # Nodes
    for nid, n in nodes.items():
        if nid not in pos:
            continue
        cx, cy = pos[nid]
        if nid == 0:
            out.append(f'<ellipse cx="{cx}" cy="{cy}" rx="42" ry="16" fill="#e0e0e0" stroke="#555"/>')
            out.append(f'<text x="{cx}" y="{cy+4}" text-anchor="middle" font-size="10" font-weight="bold">INIT (0)</text>')
        else:
            sw = "2.4" if n["revisited"] else "1.2"
            x = cx - node_w // 2
            y = cy - node_h // 2
            out.append(f'<rect x="{x}" y="{y}" width="{node_w}" height="{node_h}" rx="6" fill="{n["fill"]}" stroke="{n["border"]}" stroke-width="{sw}"/>')
            line1 = f"({n['dom']},{n['po']}) {n['kind']}"
            line2 = n["rest"].replace(" [revisited]", " *")
            out.append(f'<text x="{cx}" y="{cy-4}" text-anchor="middle" font-size="10" font-weight="bold" fill="#111">{html.escape(line1)}</text>')
            if line2:
                out.append(f'<text x="{cx}" y="{cy+12}" text-anchor="middle" font-size="9" fill="#444">{html.escape(line2)}</text>')

    out.append('</svg>')
    return "\n".join(out)

cards = []
for fname in dot_files:
    dot_path = os.path.join(graph_dir, fname)
    svg_name = fname[:-4] + ".svg"
    svg_path = os.path.join(graph_dir, svg_name)
    title, nodes, edges = parse_dot(dot_path)
    if has_dot:
        subprocess.run(["dot", "-Tsvg", dot_path, "-o", svg_path], check=True)
    else:
        svg_src = render_builtin_svg(title, nodes, edges)
        with open(svg_path, "w") as sf:
            sf.write(svg_src)
    badge = "PASS"
    bcol = "#27ae60"
    if "_DEADLOCK" in fname:
        badge, bcol = "DEADLOCK", "#c0392b"
    elif "_BUG" in fname:
        badge, bcol = "BUG", "#e74c3c"
    elif "_HALTED" in fname:
        badge, bcol = "HALTED", "#7f8c8d"
    cards.append((fname, svg_name, title, badge, bcol))

if mode == "svg":
    print(f"[visualize_graphs] Rendered {len(cards)} SVG graphs in {graph_dir}")
    sys.exit(0)

html_path = os.path.join(graph_dir, "index.html")
with open(html_path, "w") as hf:
    hf.write("""<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8">
<title>OCaml MC — TruSt Execution Graphs</title>
<style>
body { font-family: -apple-system, Helvetica, Arial, sans-serif; margin: 24px; background: #f5f6fa; color: #222; }
h1 { margin-bottom: 6px; }
.legend { margin-bottom: 20px; font-size: 13px; color: #444; }
.legend span { display: inline-block; margin-right: 14px; }
.card { background: #fff; border: 1px solid #ddd; border-radius: 8px; padding: 16px; margin-bottom: 20px; box-shadow: 0 1px 3px rgba(0,0,0,.06); }
.card-hdr { display: flex; align-items: center; gap: 10px; margin-bottom: 10px; }
.badge { color: #fff; padding: 2px 8px; border-radius: 4px; font-size: 12px; font-weight: bold; }
.svg-wrap { overflow-x: auto; }
</style></head><body>
<h1>OCaml MC — TruSt Execution Graphs</h1>
<div class="legend">
  <span><b style="color:#2c3e50">━━</b> po (program order)</span>
  <span><b style="color:#27ae60">━━</b> rf (reads-from)</span>
  <span><b style="color:#e74c3c">━━</b> co (coherence)</span>
  <span><b style="color:#2980b9">╌╌</b> spawn / wake</span>
  <span><b>Bold red border / *</b> = revisited event</span>
</div>
""")
    for fname, svg_name, title, badge, bcol in cards:
        hf.write(f'<div class="card"><div class="card-hdr"><span class="badge" style="background:{bcol}">{badge}</span><strong>{html.escape(title)}</strong> <small>({html.escape(fname)})</small></div>')
        hf.write(f'<div class="svg-wrap"><object type="image/svg+xml" data="{html.escape(svg_name)}"></object></div></div>\n')
    hf.write("</body></html>\n")

print(f"[visualize_graphs] Rendered {len(cards)} graphs ({'via dot' if has_dot else 'built-in SVG renderer'})")
print(f"[visualize_graphs] Open in browser: file://{os.path.abspath(html_path)}")
PYEOF
