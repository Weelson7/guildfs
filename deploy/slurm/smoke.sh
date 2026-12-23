#!/bin/bash
# the P4 cluster check against a running guild whose guildfs.ini and guild.toml are in $1: every
# peer answers, at least one is not a keeper, and an Archive file put from this node reads back
# byte-identically; prints one JSON report, exits 1 if a check fails
# uses the backend of $1/state, starting it and stopping it after when none runs there
set -uo pipefail

dir=$1
# the guildfs command: $GUILDFS if set, else the Python CLI (cli/ on PYTHONPATH)
read -r -a cmd <<< "${GUILDFS:-python3 -m guildfs}"
guildfs() { "${cmd[@]}" --setup "$dir/guildfs.ini" --state "$dir/state" "$@"; }
if ! guildfs --json status > /dev/null 2>&1; then
	guildfs --json start > /dev/null
	trap 'guildfs --json stop > /dev/null 2>&1' EXIT
fi

head -c 3000000 /dev/urandom > "$dir/smoke.in"
put=$(guildfs --json put "$dir/smoke.in" smoke/check.bin --class archive)
get=$(guildfs --json get smoke/check.bin "$dir/smoke.out")
status=$(guildfs --json status)
identical=false
cmp -s "$dir/smoke.in" "$dir/smoke.out" && identical=true

python3 - "$status" "$put" "$get" "$identical" <<'EOF'
import json, sys
status, put, get, identical = sys.argv[1:]
peers = json.loads(status)
report = {
    "peers": len(peers),
    "nodes": len({p["address"].rsplit(":", 1)[0] for p in peers}),
    "reachable": sum(p["reachable"] for p in peers),
    "non_keepers": sum(not p["keeper"] for p in peers),
    "put": json.loads(put),
    "get": json.loads(get),
    "identical": identical == "true",
}
report["passed"] = (
    report["peers"] >= 4 and report["nodes"] >= 3 and report["reachable"] == report["peers"]
    and report["non_keepers"] >= 1 and report["identical"]
)
print(json.dumps(report, indent=2))
sys.exit(0 if report["passed"] else 1)
EOF
