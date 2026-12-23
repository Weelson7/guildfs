"""P5 exit gates (Roadmap.md). Writes gates/P5.json; exits 0 only if every gate passes.

Builds every preset from scratch first. The mesh transport of the Roadmap is TcpDirect with
relays (Architecture §12.4): its conformance suite entry is "tcp_direct". The NAT gate runs
deploy/nat/run.sh in unprivileged namespaces, once with the relay named in guild.toml and once in
join mode, where the peers and the client know only the keeper's address; GFS_IPTABLES (and its
libraries) may come from the environment as that script documents.

Usage: python -m tools.gates.p5
"""

from __future__ import annotations

from tools.gates.common import ROOT, Gate, case_gate, cases, finish, presets, run

GUILDFSD = ROOT / "build" / "gcc" / "deploy" / "native" / "guildfsd"
NAT_TIMEOUT_S = 300
NAT_MODES = ("relayed", "join")  # run.sh: the relay named in guild.toml, or the keeper alone
SUITES = {
    "test_discovery.cpp": ("static_address_book", "rendezvous"),
    "test_transport.cpp": ("tcp_direct",),
}


def _conformance() -> Gate:
    listed = {
        f: all(f'"{n}"' in (ROOT / "tests" / "conformance" / f).read_text("utf-8") for n in names)
        for f, names in SUITES.items()
    }
    discovery, d_detail = cases("discovery conformance*")
    transport, t_detail = cases("transport conformance*")
    return {
        "name": "the discovery suite passes for StaticAddressBook and Rendezvous, and the "
        "transport suite for TcpDirect with relays",
        "passed": discovery and transport and all(listed.values()),
        "detail": {"discovery": d_detail, "transport": t_detail, "listed": listed},
    }


def _nat() -> Gate:
    passed: dict[str, bool] = {}
    logs: dict[str, str] = {}
    for mode in NAT_MODES:
        ok, log = run(
            [
                "env",
                f"GFS_NAT_MODE={mode}",
                "bash",
                str(ROOT / "deploy" / "nat" / "run.sh"),
                str(GUILDFSD),
            ],
            timeout_s=NAT_TIMEOUT_S,
        )
        passed[mode] = ok and "went through the relay" in log
        logs[mode] = log
    gate: Gate = {
        "name": "two peers behind two emulated NATs, one symmetric, exchange a file through a "
        "relay, and the internet cannot reach them: with guild.toml naming the relay, and with "
        "only the keeper's address, each peer picking its relay among the members",
        "passed": all(passed.values()),
        "detail": passed,
    }
    if not gate["passed"]:
        gate["log_tail"] = "\n".join(logs[m] for m, ok in passed.items() if not ok)
    return gate


def main() -> None:
    built = presets("every preset builds and passes", ["gcc", "clang", "asan", "tsan", "fuzz"])
    finish(
        "P5",
        [
            built,
            _conformance(),
            _nat(),
            case_gate(
                "a relay cannot impersonate either end",
                ["tcp_direct: a relay answering*", "tcp_direct: a peer behind a relay*"],
            ),
            case_gate(
                "a relayed session moves to a direct path without failing a call in flight",
                ["tcp_direct: a call in flight on a relayed session*"],
            ),
            case_gate(
                "relayed transfers load the relay's uplink in POR, and an equal direct source is preferred",
                ["por: a relayed source*", "a read prefers the holder reached directly*"],
            ),
        ],
    )


if __name__ == "__main__":
    main()
