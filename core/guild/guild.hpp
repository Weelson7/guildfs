// the description of a guild and of one machine in it, which the engine runs from; app/ reads
// guild.toml and guildfs.ini into it. GuildConfig names the implementation of each interface
// (Architecture §3) and holds the settings. Without a root key every member's key derives from the
// seed, so a guild is reproducible; with one, each member holds its own in its identity file.
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "charter/charter.hpp"
#include "common/clock.hpp"
#include "common/config.hpp"
#include "common/crypto.hpp"
#include "common/result.hpp"
#include "common/types.hpp"

namespace gfs{

// what a machine tunes in `[tuning]`: nothing that changes a format or what the guild promises, so
// members may differ; each default is the constant of common/config.hpp
struct Tuning{
	std::chrono::seconds relay_upgrade{UPGRADE_INTERVAL};   // a relayed session tries a direct path
	std::chrono::seconds keeper_down{KEEPER_DOWN_MEMORY};   // a keeper that failed is asked last
	std::chrono::seconds heartbeat{GOSSIP_HEARTBEAT};       // one liveness round
	uint32_t audit_odds = AUDIT_ODDS;                       // 1 in so many segments audited a pass
	uint32_t full_scan_every = SCAN_FULL_EVERY;             // the selective scan's passes over all
	uint32_t eta_scale = static_cast<uint32_t>(ETA_SCALE);  // POR's learning rate scale
	uint32_t chain_cache_entries = CHAIN_CACHE_ENTRIES;     // verified chains remembered
	uint32_t piece_threads = PIECE_THREADS;                 // hash, seal and open a unit's pieces
	uint32_t sessions_per_peer = SESSIONS_PER_PEER;         // outbound sessions kept to one peer
	uint32_t hedge_factor = HEDGE_FACTOR;                   // a read hedges past so many medians
	std::chrono::milliseconds hedge_floor{HEDGE_FLOOR};     // and never sooner
	uint32_t parallel_calls = MAX_PARALLEL_CALLS;           // pings, keeper or holder asks at once
	uint32_t write_spares = WRITE_SPARES;                   // targets a durable write falls back to
};

struct GuildConfig{
	std::string identity = "delegation_chain";
	std::string placement = "gcrush";
	std::string routing = "por";
	std::string redundancy = "erasure";
	std::string control = "quorum_store";  // or local_store: path records in one client's state
	// replicas of each storage class, by StorageClass value (Architecture §8)
	std::array<uint32_t, STORAGE_CLASSES> replicas{R_DEFAULT_SWARM, R_DEFAULT_ARCHIVE, R_DEFAULT_CRITICAL};
	// under redundancy "erasure", Archive and Critical write k data and m parity units instead
	uint32_t erasure_data = RS_K;
	uint32_t erasure_parity = RS_M;
	std::string codec = "raw";     // or lz4
	std::string cipher = "aegis";  // or xchacha; plain seals nothing
	std::string storage = "local_disk";
	std::string transport = "tcp_direct";  // in_process only joins members inside one process
	std::string discovery = "rendezvous";  // or static_address_book: the guild file's addresses
	std::string chunking = "gear";         // or fixed: segments of SEGMENT_SIZE
	std::string liveness = "swim";         // or heartbeat: direct pings only
	std::string write = "chain";           // or direct: the writer sends every replica itself
	std::string fetch = "dynamic";         // or static: calls dealt round robin, the baseline
	std::string repair = "selective";      // or full: every file at every pass, the baseline
	uint32_t peers = 1;
	uint64_t peer_capacity_bytes = SEGMENT_SIZE;
	uint32_t seed = 0;           // derives every key in the guild, unless it has a root key
	std::optional<PeerId> root;  // the guild root's public key: members then hold their own keys
	// the founders the charter names, each a root of invitation chains; empty: the root alone
	std::vector<PeerId> founders;
	uint32_t critical_approvals = CRITICAL_APPROVALS;
	// how often a keeper looks for segments to repair, and how long a lost holder may stay away
	// before its units are rewritten (Architecture §13.5); tests shorten them
	std::chrono::seconds repair_scan{REPAIR_SCAN_INTERVAL};
	std::chrono::seconds repair_delay_archive{REPAIR_DELAY_ARCHIVE};
	std::chrono::seconds repair_delay_critical{REPAIR_DELAY_CRITICAL};
	std::chrono::seconds scrub_interval{SCRUB_INTERVAL};  // how often a peer checks its units
	WallClock clock = wall_us;                            // dates the client's certificates and checks them
	Tuning tuning;
};

// a module guildfs.ini picks an implementation of, the field holding its name, and the names it
// may take, the default first, empty past the last
struct ModuleChoice{
	std::string_view name;
	std::string GuildConfig::*field;
	std::array<std::string_view, 3> implementations;
};

inline constexpr std::array MODULES{
	ModuleChoice{"placement", &GuildConfig::placement, {"gcrush", "round_robin"}},
	ModuleChoice{"routing", &GuildConfig::routing, {"por", "greedy_nearest"}},
	ModuleChoice{"redundancy", &GuildConfig::redundancy, {"erasure", "replication"}},
	ModuleChoice{"codec", &GuildConfig::codec, {"raw", "lz4"}},
	ModuleChoice{"cipher", &GuildConfig::cipher, {"aegis", "xchacha", "plain"}},
	ModuleChoice{"identity", &GuildConfig::identity, {"delegation_chain", "flat_acl"}},
	ModuleChoice{"control", &GuildConfig::control, {"quorum_store", "local_store"}},
	ModuleChoice{"storage", &GuildConfig::storage, {"local_disk", "in_memory"}},
	ModuleChoice{"transport", &GuildConfig::transport, {"tcp_direct", "in_process"}},
	ModuleChoice{"discovery", &GuildConfig::discovery, {"rendezvous", "static_address_book"}},
	ModuleChoice{"chunking", &GuildConfig::chunking, {"gear", "fixed"}},
	ModuleChoice{"liveness", &GuildConfig::liveness, {"swim", "heartbeat"}},
	ModuleChoice{"write", &GuildConfig::write, {"chain", "direct"}},
	ModuleChoice{"fetch", &GuildConfig::fetch, {"dynamic", "static"}},
	ModuleChoice{"repair", &GuildConfig::repair, {"selective", "full"}}};

// a peer of the guild. Without a root key its key derives from its name; peers on one host share a
// host failure domain. Only keepers hold Archive and Critical units (Architecture §8).
struct PeerConfig{
	std::string name;
	std::string host;
	uint16_t port = 0;
	uint32_t region = 0;
	uint32_t owner = 0;
	uint64_t capacity_bytes = 0;
	bool keeper = false;
	bool relays = false;        // forwards sessions for peers behind it (Architecture §12.4)
	std::string relay;          // the peer it is reached through, from behind a NAT; or empty
	bool reachable = true;      // false: behind a NAT, it picks a relay itself if none is named
	std::optional<PeerId> key;  // its public key, when [guild] names a root
};

// a named member who uses the guild as a client (`guildfs --as <name>`); an approver may approve
// the deletion of a Critical file (Architecture §11.3)
struct UserConfig{
	std::string name;
	bool approver = false;
	std::optional<PeerId> key;  // its public key, when [guild] names a root
};

// what every member of the guild shares, its members and their keys, under this machine's modules
// and settings
// NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them
struct GuildFile{
	GuildConfig config;  // guildfs.ini's, with the root key and what the charter sets
	std::vector<PeerConfig> peers;
	std::vector<UserConfig> users;
	// the charter of a guild that names founders, and their seals over it (Architecture 0.1)
	std::optional<Charter> charter{};
	std::vector<Seal> seals{};
};

// what is this machine's own; relative paths in guildfs.ini are taken from its directory
struct Machine{
	std::string guild = "guild.toml";  // the guild file
	std::string peer{};                // the [[peer]] it runs (guildfs serve)
	std::string peer_identity{};       // that peer's identity file, in a guild with a root key
	std::string data{};                // that peer's data directory; with none, all in memory
	std::string listen_host{};         // where that peer listens, if not at its guild file address
	uint16_t listen_port = 0;          // and on which port, if not its guild file port
	std::string user{};                // the [[user]] its client acts as, or the guild's client
	std::string identity{};            // its client's identity file, in a guild with a root key
	std::string state = ".guildfs";    // its client's state directory
};
// NOLINTEND(readability-redundant-member-init)

// whether `name` is one of the implementations `module` may take
[[nodiscard]] bool is_implementation(const ModuleChoice &module, std::string_view name);

// why `config` cannot run on a machine, or nothing; `joins` when a peer of the guild file joins
// from a keeper's address. Each message gives the rule's reason.
[[nodiscard]] std::optional<std::string> invalid(const GuildConfig &config, bool joins = false);

// whether a peer of `file` joins from a keeper's address: reachable = false, and no relay named
[[nodiscard]] bool joins(const GuildFile &file);

// byte values in key seeds: append only, so a seed keeps naming the same key
enum class Role : uint8_t { root = 0, client = 1, peer = 2, user = 3 };

// the key of the member of `role` called `name`; the root and the client have one each
[[nodiscard]] KeyPair key_for(const GuildConfig &config, Role role, std::string_view name = {});

// CLIENT_LAYER's secret in a guild of seed-derived keys, derived from the seed like every key
[[nodiscard]] Secret seed_secret(const GuildConfig &config);

// the key the guild is named after, its root's, given or derived from the seed; and the founders,
// each a root of trust: the charter's, or the root alone
[[nodiscard]] PeerId root_of(const GuildConfig &config);
[[nodiscard]] std::vector<PeerId> founders_of(const GuildConfig &config);

[[nodiscard]] PeerId peer_id(const GuildFile &file, const PeerConfig &peer);

// a key as guild.toml writes it, 64 lowercase hex digits, and back
[[nodiscard]] std::string hex_of(const PeerId &key);
[[nodiscard]] Result<PeerId> parse_key(std::string_view hex);

// by StorageClass value
inline constexpr std::array<std::string_view, STORAGE_CLASSES> STORAGE_CLASS_NAMES{"swarm", "archive",
                                                                                   "critical"};

[[nodiscard]] std::string_view name_of(StorageClass storage_class);

}  // namespace gfs
