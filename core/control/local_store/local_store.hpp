// LocalStore: the control plane of a one-process guild, and the durable store under QuorumStore's
// replicas. A causal context is the set of put sequence numbers it covers (Architecture §13.2).
// On a file, a change is saved before it returns and undone if it cannot be: a put appends to
// `<file>.log`, folded into the state once as large (RAMCloud's log and cell storage, lecture 5).
// `<file>.lock` keeps a second process out. Thread-safe: each call holds the lock, its save included.
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "control/api.hpp"
#include "file/api.hpp"

namespace gfs{

class Reader;
class Writer;

class LocalStore final : public IControlPlaneBackend{
public:
	LocalStore() = default;
	[[nodiscard]] static Result<std::unique_ptr<LocalStore>> open(std::filesystem::path file);

	// a one-process guild has no keepers to lay its records out on
	[[nodiscard]] Topology layout() const override { return {}; }
	[[nodiscard]] Result<void> publish_layout(const Topology & /*next*/) override { return {}; }
	[[nodiscard]] Result<Versioned> get(ByteView key) override;
	[[nodiscard]] Result<void> put(ByteView key, ByteView value, ByteView context) override;
	[[nodiscard]] Result<Scan> scan(const ScanFrom &from) override;

private:
	struct Sibling{
		uint64_t sequence = 0;
		Bytes value;
	};

	// what a read of a key holding `siblings` answers
	[[nodiscard]] static Versioned versioned(const std::vector<Sibling> &siblings);
	static void encode_siblings(const std::vector<Sibling> &siblings, Writer &w);
	[[nodiscard]] static std::vector<Sibling> decode_siblings(Reader &r);
	[[nodiscard]] Result<void> load(ByteView saved);
	[[nodiscard]] Bytes log_record(const Bytes &key) const;
	[[nodiscard]] Result<void> replay(ByteView log);
	[[nodiscard]] Result<void> write_state();
	[[nodiscard]] Result<void> empty_log();
	[[nodiscard]] bool fold_due() const;
	[[nodiscard]] Result<void> append(const Bytes &key);

	// a mutex, not a queue: a caller waits for its own change to be saved. It guards everything
	// below, the files included.
	mutable std::mutex mutex_;
	std::map<Bytes, std::vector<Sibling>> records_;
	uint64_t next_sequence_ = 1;
	std::optional<std::filesystem::path> file_;
	std::filesystem::path log_;
	uint64_t state_size_ = 0;  // bytes of the state file
	uint64_t log_size_ = 0;    // bytes of whole records in the log
	bool must_fold_ = true;    // the log is missing or may end in a partial record
	std::optional<FileLock> lock_;
};

}  // namespace gfs
