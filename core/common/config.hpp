// every tunable and protocol constant, named as in Architecture §16
// compile-time defaults, guildfs.ini overrides some of them (app/setup.hpp)
// invariants between constants are the static_asserts at the end
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace gfs{

inline constexpr uint64_t KiB = 1024;
inline constexpr uint64_t MiB = 1024 * KiB;
inline constexpr uint64_t GiB = 1024 * MiB;

// segments end where their content says (Architecture §5.3): between SEGMENT_MIN_SIZE and
// SEGMENT_SIZE, about SEGMENT_MIN_SIZE plus 2^SEGMENT_CUT_BITS on average. A unit is hashed, fetched
// and checked by PIECE_SIZE pieces, at most PIECES_PER_CALL in one call.
inline constexpr uint64_t SEGMENT_SIZE = 64 * MiB;
inline constexpr uint64_t SEGMENT_MIN_SIZE = SEGMENT_SIZE / 4;
inline constexpr uint32_t SEGMENT_CUT_BITS = 24;
inline constexpr uint64_t PIECE_SIZE = MiB;
inline constexpr uint32_t PIECES_PER_CALL = 4;
// segments a whole read fetches ahead of the one it waits for, so the holders' links are busy while
// a segment is decoded and handed over; a read holds that many segments more
inline constexpr size_t READ_AHEAD = 2;
// threads that hash or seal the pieces of one unit at once
inline constexpr size_t PIECE_THREADS = 8;
inline constexpr uint32_t MAX_DELEGATION_DEPTH = 8;
// units of each storage class (Architecture §8), a Swarm write keeps one copy where it is placed
inline constexpr size_t STORAGE_CLASSES = 3;
inline constexpr uint32_t R_DEFAULT_SWARM = 1;
inline constexpr uint32_t R_DEFAULT_ARCHIVE = 3;
inline constexpr uint32_t R_DEFAULT_CRITICAL = 5;
// default erasure data and parity units, and the most units an erasure code may have (§9)
inline constexpr uint32_t RS_K = 4;
inline constexpr uint32_t RS_M = 2;
inline constexpr uint32_t MAX_ERASURE_UNITS = 16;
// from Scavenger's P2 sweep, kept by GuildFS's P2 measurements
inline constexpr double ETA_SCALE = 40.0;
inline constexpr double GAMMA = 0.99;
// POR's horizon H (Architecture §10.2): a quantile of transfer times, its start value and floor, in s
inline constexpr double POR_HORIZON_QUANTILE = 0.9;
inline constexpr double POR_INITIAL_HORIZON_S = 1.0;
inline constexpr double POR_MIN_HORIZON_S = 1e-6;
// POR's prior for an unmeasured peer, and the floor of its optimistic bound as a fraction of the mean
inline constexpr double POR_PRIOR_BYTES_PER_S = 100e6;
inline constexpr double POR_MIN_COST_FRACTION = 0.1;
// sessions (Architecture §12.2): the hello's magic ("GFS1") and version, its nonce, and the largest
// frame and chain a peer accepts. A frame carries at most one unit.
inline constexpr uint32_t SESSION_MAGIC = 0x31534647;
inline constexpr uint8_t SESSION_VERSION = 6;
inline constexpr size_t SESSION_NONCE_SIZE = 32;
inline constexpr uint64_t MAX_FRAME_BYTES = SEGMENT_SIZE + 64 * KiB;
// largest unit: a segment and what a cipher adds to each of its pieces
inline constexpr uint64_t MAX_UNIT_BYTES = SEGMENT_SIZE + 32 * KiB;
inline constexpr uint64_t MAX_UNIT_PIECES = (MAX_UNIT_BYTES + PIECE_SIZE - 1) / PIECE_SIZE;
inline constexpr size_t MAX_PROOF_BYTES = 64 * KiB;
// largest handshake frame, and the chunks a frame's body is read in, so memory follows the bytes
// that arrive, not the length claimed
inline constexpr uint64_t MAX_HANDSHAKE_FRAME_BYTES = MAX_PROOF_BYTES + KiB;
inline constexpr uint64_t RECV_CHUNK_BYTES = MiB;
// a session frame is sealed in records of this size, on several threads
inline constexpr uint64_t SESSION_RECORD_BYTES = MiB;
// TcpDirect inbound side: calls queued before readers wait, threads that run them, the accept loop's
// shutdown poll, and sessions served at once (one thread each)
inline constexpr size_t INBOUND_QUEUE_CALLS = 64;
inline constexpr size_t DISPATCH_THREADS = 4;
inline constexpr std::chrono::milliseconds ACCEPT_POLL{100};
inline constexpr size_t MAX_INBOUND_SESSIONS = 64;
// a chained put sends a unit in parts of this size, so a holder passes one on while the next
// arrives (Architecture §11.2)
inline constexpr uint64_t CHAIN_PART_BYTES = 4 * MiB;
// outbound sessions a TcpDirect keeps to one peer, so calls to it run side by side
inline constexpr size_t SESSIONS_PER_PEER = 4;
// inbound handshakes under way and how long one may take, the oldest dropped when full so stalled
// ones cannot keep a member out; then how long an inbound session may sit idle
inline constexpr size_t MAX_PENDING_HANDSHAKES = 8;
inline constexpr std::chrono::seconds HANDSHAKE_TIMEOUT{2};
inline constexpr std::chrono::minutes SESSION_IDLE_TIMEOUT{5};
// relays (Architecture §12.4): request magic ("GFSR"), standby connections kept per peer and their
// renewal (NAT mappings of idle TCP last minutes), the time one path gets before the next, and how
// often a relayed session retries a direct path
inline constexpr uint32_t RELAY_MAGIC = 0x52534647;
inline constexpr size_t MAX_STANDBY = 2;
inline constexpr std::chrono::seconds STANDBY_REFRESH{60};
inline constexpr std::chrono::seconds CONNECT_ATTEMPT_TIMEOUT{4};
inline constexpr std::chrono::seconds UPGRADE_INTERVAL{30};
// attempts of one call, the second on a fresh session, and the deadline of a ping
inline constexpr int CALL_ATTEMPTS = 2;
inline constexpr std::chrono::milliseconds PING_TIMEOUT{1000};
inline constexpr size_t MAX_PARALLEL_CALLS = 32;  // pings or quorum asks in flight at once
// a read's call is hedged after HEDGE_FACTOR times the median of its read's served calls, never
// sooner than HEDGE_FLOOR, which alone applies until the first call returns
inline constexpr uint32_t HEDGE_FACTOR = 3;
inline constexpr std::chrono::milliseconds HEDGE_FLOOR{50};
// spare targets a durable write asks placement for, used in order when a target refuses
inline constexpr uint32_t WRITE_SPARES = 2;
// a unit transfer may take RPC_TIMEOUT plus its size at this rate, below a 20 Mbit/s uplink (§14)
inline constexpr uint64_t MIN_TRANSFER_BYTES_PER_S = MiB;
// a transfer that keeps moving may pass its deadline but never runs slower than this overall, so a
// peer that trickles bytes holds a reader for a bounded time
inline constexpr uint64_t SLOW_TRANSFER_BYTES_PER_S = 64 * KiB;
// distinct approvers a Critical deletion needs by default (Architecture §11.3)
inline constexpr uint32_t CRITICAL_APPROVALS = 2;
// layout epoch of a guild before any change (Architecture §13.1)
inline constexpr uint64_t FIRST_EPOCH = 1;
// exp() overflows a double above about 709
inline constexpr double EXP_ARG_MAX = 700.0;
// a record keeps a write quorum through two lost keepers, as an Archive file keeps a holder, so
// repair can commit what it rewrote
inline constexpr uint32_t METADATA_REPLICAS = 5;
inline constexpr uint32_t METADATA_QUORUM = 3;
inline constexpr std::chrono::seconds GOSSIP_HEARTBEAT{1};
inline constexpr uint32_t SWIM_INDIRECT = 3;
inline constexpr std::chrono::seconds DEAD_TIMEOUT{10};
inline constexpr std::chrono::seconds RPC_TIMEOUT{5};
// how often a keeper scans its files for segments to repair
inline constexpr std::chrono::minutes REPAIR_SCAN_INTERVAL{1};
// how often a peer reads back its units and drops those that fail their hash (Architecture §13.5).
// A day reads a full 4 TB disk at about 50 MB/s.
inline constexpr std::chrono::hours SCRUB_INTERVAL{24};
// wait before repairing, most unavailability is transient (Ford et al., OSDI 2010)
inline constexpr std::chrono::minutes REPAIR_DELAY_CRITICAL{15};
inline constexpr std::chrono::hours REPAIR_DELAY_ARCHIVE{24};
// audits (Architecture §13.5): in each repair pass a segment's primary challenges one other holder
// on one random piece with odds of 1 in AUDIT_ODDS
inline constexpr uint32_t AUDIT_ODDS = 16;
// the selective repair scan looks at every file once in this many passes, so a change it missed is
// repaired late rather than never
inline constexpr uint64_t SCAN_FULL_EVERY = 60;
inline constexpr std::chrono::days TOMBSTONE_RETENTION_ARCHIVE{30};
inline constexpr std::chrono::days TOMBSTONE_RETENTION_CRITICAL{90};
// a purge leaves alone a unit stored again within this window, longer than any write, since a write
// in flight may commit a manifest that shares it (Architecture §11.3); a holder lists the units
// older than that UNITS_PER_LIST at a time
inline constexpr std::chrono::days PURGE_WRITE_WINDOW{7};
inline constexpr size_t UNITS_PER_LIST = size_t{1} << 18U;
// how a storage backend says it kept a unit for that reason
inline constexpr std::string_view STORED_AGAIN = "stored again since";
// in-flight memory per peer: inbound requests and responses a TcpDirect holds at once
inline constexpr uint64_t MEM_LIMIT = 512 * MiB;
// a freed buffer this large goes back to the system at once (file/api.hpp): below a segment's
// smallest size, above a piece, so pieces stay cheap to allocate
inline constexpr uint64_t RELEASED_ABOVE_BYTES = 8 * MiB;
// most replicas a class may ask for, so a segment's units together fit MEM_LIMIT (Architecture §16)
inline constexpr uint32_t MAX_REPLICAS = MEM_LIMIT / SEGMENT_SIZE;

// identifiers (Architecture §5): Ed25519 public keys and BLAKE2b-256 hashes are 32 bytes
inline constexpr size_t ID_SIZE = 32;
// error messages name an identifier by its first bytes, in hex
inline constexpr size_t SHORT_ID_BYTES = 4;
// failure-domain levels of a peer, outermost first: region, owner, host (Architecture §7.1)
inline constexpr size_t DOMAIN_LEVELS = 3;

// wire size of a unit reference: a layer and a unit id (Architecture §12.2)
inline constexpr size_t UNIT_REF_SIZE = sizeof(uint32_t) + ID_SIZE;

// signatures (Architecture §6): Ed25519 sizes, and the longest domain tag a signature carries
inline constexpr size_t SIGNATURE_SIZE = 64;
inline constexpr size_t SECRET_KEY_SIZE = 64;
inline constexpr size_t SEED_SIZE = 32;
inline constexpr size_t MAX_DOMAIN_TAG = 255;
// encryption (Architecture §5.4, §12.2): XChaCha20-Poly1305 keys, nonces and tags, the AEGIS-256
// tag, and X25519 session keys
inline constexpr size_t SECRET_SIZE = 32;
inline constexpr size_t AEAD_NONCE_SIZE = 24;
inline constexpr size_t AEAD_TAG_SIZE = 16;
inline constexpr size_t AEGIS_TAG_SIZE = 32;

// certificates and revocations (Architecture §6.1, §6.3), a chain holds one per delegation plus the root
inline constexpr uint8_t CERTIFICATE_FORMAT = 1;
inline constexpr size_t MAX_GRANTS = 16;
inline constexpr size_t MAX_CHAIN_CERTIFICATES = MAX_DELEGATION_DEPTH + 1;
inline constexpr size_t MAX_REVOCATIONS = 1U << 16U;
inline constexpr size_t REVOCATION_BYTES = ID_SIZE + 2 * sizeof(uint64_t) + SIGNATURE_SIZE;
// validity of the certificates the composition root issues, expiry bounds the damage of a
// revocation that has not reached every peer (Architecture §6.3)
inline constexpr std::chrono::days CERTIFICATE_LIFETIME{90};
// how far a certificate's validity starts before it is issued, for peers whose clocks lag
inline constexpr std::chrono::minutes CERTIFICATE_SKEW{10};
// longest chain encoding: a count, then certificates of a format byte, two keys and the guild hash,
// three integers, MAX_GRANTS grants (layer, bits, depth) and a signature
inline constexpr size_t MAX_CERTIFICATE_BYTES = 1 + (3 * ID_SIZE) + (3 * sizeof(uint64_t)) + 1 +
                                                (MAX_GRANTS * (2 * sizeof(uint32_t) + 1)) + SIGNATURE_SIZE;
inline constexpr size_t MAX_CHAIN_BYTES = 1 + (MAX_CHAIN_CERTIFICATES * MAX_CERTIFICATE_BYTES);
// verified chains a DelegationChain remembers, every member of a guild many times over
inline constexpr size_t CHAIN_CACHE_ENTRIES = 1024;
// signatures found valid that a process remembers, 32 bytes each: the records a keeper scans again
// at every repair pass
inline constexpr size_t SIGNATURE_CACHE_ENTRIES = size_t{1} << 18U;
// bytes of a chain its cache key hashes: the count, the leaf's subject, issuer, guild, validity and
// serial, and the start of its grants; the whole chain took 4 times as long (decisions.md)
inline constexpr size_t CHAIN_KEY_HASHED_BYTES = 128;

// manifests and version vectors (Architecture §5.2, §13.2). A manifest must also fit one record,
// which caps a file near 360 GiB at 3 replicas (put_file checks it first). A wrapped key takes 72
// bytes with XChaCha20-Poly1305. Format 4: a segment's key and plaintext hash come from its content.
inline constexpr uint8_t MANIFEST_FORMAT = 5;
inline constexpr size_t MAX_PATH_BYTES = 4096;
inline constexpr size_t MAX_SEALED_KEY_BYTES = 96;
inline constexpr size_t MAX_SEGMENTS = 1U << 16U;
inline constexpr size_t MAX_VARINT_BYTES = 10;
inline constexpr size_t MAX_UNITS = 255;
inline constexpr size_t MAX_APPROVALS = 16;
inline constexpr size_t MAX_VECTOR_ENTRIES = 256;
// concurrent versions a path record keeps before a write that saw them must resolve them
inline constexpr size_t MAX_RECORD_SIBLINGS = 64;
// a record key is a path and at most 64 bytes around it ("version/<layer>/<length>:...#<20 digits>").
// A merged record fits one frame and is small enough that a read waiting for it gives up in seconds.
inline constexpr size_t MAX_KEY_BYTES = MAX_PATH_BYTES + 64;
inline constexpr uint64_t MAX_RECORD_BYTES = 8 * MiB;
// a keeper answers a scan with about this many bytes of records at a time (§13.2)
inline constexpr uint64_t SCAN_BYTES = 4 * MiB;
// how long a QuorumStore skips a keeper that just failed it, while the others make a quorum
inline constexpr std::chrono::seconds KEEPER_DOWN_MEMORY{30};

// files on disk (Architecture §11): a durable write's temporary suffix, file modes, LocalStore format
inline constexpr std::string_view TEMP_SUFFIX = ".tmp";
inline constexpr unsigned FILE_MODE = 0644;
inline constexpr unsigned SECRET_FILE_MODE = 0600;  // a file holding a secret key
// format 3 ends in a hash of the bytes before it, no other format loads
inline constexpr uint8_t LOCAL_STORE_FORMAT = 4;

static_assert(RS_K >= 1 && RS_M >= 1);
static_assert(GAMMA > 0.0 && GAMMA < 1.0);
static_assert(POR_HORIZON_QUANTILE > 0.0 && POR_HORIZON_QUANTILE < 1.0);
static_assert(POR_MIN_COST_FRACTION > 0.0 && POR_MIN_COST_FRACTION <= 1.0);
static_assert(DEAD_TIMEOUT > GOSSIP_HEARTBEAT);
static_assert(MAX_PENDING_HANDSHAKES < MAX_INBOUND_SESSIONS);
static_assert(2 * METADATA_QUORUM > METADATA_REPLICAS, "read and write quorums must overlap");
static_assert(METADATA_QUORUM <= METADATA_REPLICAS);
static_assert(METADATA_REPLICAS - METADATA_QUORUM >= R_DEFAULT_ARCHIVE - 1,
              "a record outlives as many lost keepers as an Archive file");
static_assert(SHORT_ID_BYTES <= ID_SIZE);
static_assert(sizeof(uint64_t) <= ID_SIZE);
static_assert(MAX_CHAIN_CERTIFICATES <= UINT8_MAX && MAX_GRANTS <= UINT8_MAX);
static_assert(MAX_APPROVALS <= UINT8_MAX && MAX_UNITS <= UINT8_MAX);
static_assert(MAX_CHAIN_BYTES <= MAX_PROOF_BYTES);
static_assert(RS_K + RS_M <= MAX_UNITS && R_DEFAULT_CRITICAL <= MAX_REPLICAS);
static_assert(MAX_REPLICAS <= MAX_UNITS);
static_assert(R_DEFAULT_SWARM >= 1 && R_DEFAULT_ARCHIVE >= 1);
static_assert(SEGMENT_MIN_SIZE + (uint64_t{1} << SEGMENT_CUT_BITS) < SEGMENT_SIZE);
static_assert(SEGMENT_SIZE % PIECE_SIZE == 0 && MAX_UNIT_BYTES + KiB < MAX_FRAME_BYTES);
static_assert(PIECES_PER_CALL * PIECE_SIZE < MAX_FRAME_BYTES);

}  // namespace gfs
