"""experiments on emulated networks, in unprivileged namespaces: relayed against direct transfers
over the two NATs of deploy/nat/run.sh, concurrent clients through one uplink, repair time with
home uplinks (uplinks.sh) compared with the estimate of Architecture §14 (what a lost holder
held, over one uplink), and the same repair over 4, 6 and 8 keepers against declustering"""

from __future__ import annotations

import os
import sys
from pathlib import Path

from tools.eval.models import declustered_s, shared_uplink
from tools.eval.stats import Row, sized, summarise
from tools.gates.common import ROOT, json_rows, run

GUILDFSD = ROOT / "build" / "gcc" / "deploy" / "native" / "guildfsd"
CLI = ROOT / "cli"
IPTABLES = Path.home() / ".cache" / "gfs-deps" / "iptables"
NAT_BYTES = 8_000_000
RATES = ("20mbit", "100mbit")
WAN_CLIENTS = (1, 2, 4)
REPAIR_RATE = "20mbit"
REPAIR_FILES = 4
REPAIR_FILE_BYTES = 4_000_000
KEEPERS = (4, 6, 8)
TIMEOUT_S = 900
MBIT = 1e6


def _iptables_env() -> dict[str, str]:
    """GFS_IPTABLES as given, else the unpacked build of reference_nat_iptables, if any"""
    if "GFS_IPTABLES" in os.environ or not IPTABLES.exists():
        return {}
    lib = IPTABLES / "usr" / "lib" / "x86_64-linux-gnu"
    return {
        "GFS_IPTABLES": str(IPTABLES / "usr" / "sbin" / "iptables-nft"),
        "LD_LIBRARY_PATH": str(lib),
        "XTABLES_LIBDIR": str(lib / "xtables"),
    }


def _last_json(cmd: list[str], env: dict[str, str]) -> Row:
    """the last JSON line `cmd` prints, run with `env` added to the environment"""
    ok, log = run(["env", *(f"{k}={v}" for k, v in env.items()), *cmd], timeout_s=TIMEOUT_S)
    rows = json_rows(log)
    if not ok or not rows:
        raise RuntimeError(f"{' '.join(cmd)} failed:\n{log}")
    return rows[-1]


def _nat_once(mode: str, rate: str, nbytes: int = NAT_BYTES, clients: int = 1) -> Row:
    """one run of the NAT scenario; MB/s count the bytes of every client"""
    env = {**_iptables_env(), "GFS_NAT_MODE": mode, "GFS_NAT_RATE": rate}
    env |= {"GFS_NAT_BYTES": str(nbytes), "GFS_NAT_CLIENTS": str(clients)}
    row = _last_json(["bash", str(ROOT / "deploy" / "nat" / "run.sh"), str(GUILDFSD)], env)
    row["put_MBps"] = clients * nbytes / float(row["put_s"]) / 1e6
    row["get_MBps"] = clients * nbytes / float(row["get_s"]) / 1e6
    return row


def relayed_direct(runs: int) -> list[Row]:
    samples: list[Row] = []
    for _ in range(runs):
        for rate in RATES:
            samples += [_nat_once(mode, rate) for mode in ("direct", "relayed")]
    return summarise(samples, ("rate", "mode"))


def _rate_bits(rate: str) -> float:
    return float(rate.removesuffix("mbit")) * MBIT


def _wan_once(rate: str, clients: int) -> Row:
    """`clients` puts at once through b's uplink, relayed; per client against the uplink's share"""
    row = _nat_once("relayed", rate, sized(NAT_BYTES, 2_000_000), clients)
    row["clients"] = clients
    row["put_MBps_per_client"] = row["put_MBps"] / clients
    row["uplink_share_MBps"] = shared_uplink(_rate_bits(rate), clients) / 1e6
    row["measured_over_share"] = row["put_MBps_per_client"] / row["uplink_share_MBps"]
    return row


def wan_clients(runs: int) -> list[Row]:
    """the NAT scenario's relayed mode with 1, 2 and 4 clients, interleaved within each run"""
    samples: list[Row] = []
    for _ in range(runs):
        for rate in RATES:
            samples += [_wan_once(rate, c) for c in WAN_CLIENTS]
    return summarise(samples, ("rate", "clients"))


def _uplinks(files: int, nbytes: int, keepers: int) -> Row:
    args = [str(GUILDFSD), str(CLI), REPAIR_RATE, str(files), str(nbytes), str(keepers)]
    script = ROOT / "tools" / "eval" / "uplinks.sh"
    return _last_json(["bash", str(script), *args], {"GFS_PYTHON": sys.executable})


def _repair_once() -> Row:
    row = _uplinks(REPAIR_FILES, REPAIR_FILE_BYTES, 5)
    transfer_s = float(row["repair_s"]) - float(row["delay_s"])
    row["transfer_s"] = transfer_s
    row["estimate_s"] = declustered_s(float(row["lost_bytes"]), _rate_bits(REPAIR_RATE), 1)
    row["measured_over_estimate"] = transfer_s / row["estimate_s"]
    return row


def repair_uplinks(runs: int) -> list[Row]:
    return summarise([_repair_once() for _ in range(runs)], ("rate",))


def _declustered_once(keepers: int) -> Row:
    """one lost keeper of `keepers`, against its bytes over the uplinks of the survivors"""
    row = _uplinks(sized(32, 4), sized(4_000_000, 1_000_000), keepers)
    lost, rate = float(row["lost_bytes"]), _rate_bits(REPAIR_RATE)
    row["transfer_s"] = float(row["repair_s"]) - float(row["delay_s"])
    row["one_uplink_s"] = declustered_s(lost, rate, 1)
    row["declustered_s"] = declustered_s(lost, rate, keepers - 1)
    row["measured_over_declustered"] = row["transfer_s"] / row["declustered_s"]
    # the work is not split evenly: the survivor that sent most sets the time
    sent = [float(b) for b in row.get("sent_bytes", [])]
    if sent:
        row["busiest_share"] = max(sent) / sum(sent)
        row["busiest_s"] = declustered_s(max(sent), rate, 1)
    return row


def declustered(runs: int) -> list[Row]:
    """repair over 4, 6 and 8 keepers, interleaved within each run"""
    samples: list[Row] = []
    for _ in range(runs):
        samples += [_declustered_once(k) for k in KEEPERS]
    return summarise(samples, ("keepers",))
