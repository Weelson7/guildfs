"""The guild as one member sees it, drawn for the report with matplotlib, with the course's graph
methods over it printed as the TUI's Graph screen shows them (cli/guildfs/tui/model.py):

  guildfs graph "" --json > guild.json
  python -m tools.eval.guild_graph guild.json guild.png

The layout is layered as in the TUI: the root on top, the members in a row under it, the files at
the bottom. Delegations are grey lines, relays dashed purple, holdings dotted blue; a peer this
member could not reach is framed in red.
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

import matplotlib

matplotlib.use("Agg")  # files only, no display
import matplotlib.pyplot as plt
from matplotlib.lines import Line2D

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "cli"))
from guildfs.tui.model import GuildGraph, report

STYLES = {
    "delegates": ("0.6", "-"),
    "relayed_by": ("tab:purple", "--"),
    "holds": ("tab:blue", ":"),
}
LAYERS = {"root": 2, "peer": 1, "user": 1, "file": 0}


def positions(g: GuildGraph) -> dict[str, tuple[float, float]]:
    """each vertex spread evenly along the row of its layer"""
    rows: dict[int, list[str]] = {}
    for vid, v in g.vertices.items():
        rows.setdefault(LAYERS[v["kind"]], []).append(vid)
    return {
        vid: ((i + 1) / (len(ids) + 1), float(layer))
        for layer, ids in rows.items()
        for i, vid in enumerate(ids)
    }


def draw(g: GuildGraph, out: Path) -> None:
    at = positions(g)
    fig, ax = plt.subplots(figsize=(10, 5))
    for a, b, kind in g.edges:
        colour, line = STYLES[kind]
        xs, ys = (at[a][0], at[b][0]), (at[a][1], at[b][1])
        ax.plot(xs, ys, color=colour, linestyle=line, linewidth=1, zorder=1)
    for vid, (x, y) in at.items():
        v = g.vertices[vid]
        down = v["kind"] == "peer" and not v.get("reachable")
        frame = {"boxstyle": "round", "fc": "white", "ec": "red" if down else "0.3"}
        label = "root" if v["kind"] == "root" else g.label(vid)
        ax.text(x, y, label, ha="center", va="center", fontsize=8, zorder=2, bbox=frame)
    keys = [Line2D([], [], color=c, linestyle=s, label=k) for k, (c, s) in STYLES.items()]
    ax.legend(handles=keys, loc="lower right", fontsize=8)
    ax.set_xlim(0, 1)
    ax.set_ylim(-0.5, 2.5)
    ax.set_axis_off()
    fig.tight_layout()
    fig.savefig(out, dpi=150)
    plt.close(fig)


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print(__doc__, file=sys.stderr)
        return 2
    data = json.loads(Path(argv[0]).read_text("utf-8"))
    g = GuildGraph.of([*data["vertices"], *data["edges"]])
    draw(g, Path(argv[1]))
    print("\n".join(report(g)))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
