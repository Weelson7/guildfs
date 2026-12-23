// the smallest guild (Roadmap P0): in-process peers built from a config of implementation names,
// owned together; every key derives from the config's seed, so a guild is reproducible
// the client holds READ and WRITE in layer 0, from the guild root (Architecture §6)
// a static topology, no control plane, no keepers: the production roles are in engine/roles.hpp
#pragma once

#include <memory>

#include "engine/standard/segment_io.hpp"
#include "guild/guild.hpp"

namespace gfs::test{

class Guild{
public:
	struct Parts;  // the owned implementations; defined in smallest_guild.cpp

	explicit Guild(std::unique_ptr<Parts> parts);
	Guild(const Guild &) = delete;
	Guild &operator=(const Guild &) = delete;
	Guild(Guild &&) = delete;
	Guild &operator=(Guild &&) = delete;
	~Guild();

	// writes as the guild's client peer, which may read and write layer 0
	[[nodiscard]] Result<SegmentRecord> write(const SegmentWrite &write);
	[[nodiscard]] Result<Bytes> read(const SegmentRead &read, StorageClass storage_class);
	[[nodiscard]] const Topology &topology() const;

private:
	std::unique_ptr<Parts> parts_;
};

// the config of a guild in one process: transport in_process, storage in_memory
[[nodiscard]] GuildConfig small_config();

// `config` passes invalid() (guild/guild.hpp) but for its transport, which is in_process
[[nodiscard]] Result<std::unique_ptr<Guild>> compose(const GuildConfig &config);

}  // namespace gfs::test
