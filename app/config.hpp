// guild.toml, the guild file (Roadmap P3): what every member shares, its members and their keys;
// modules and settings are in each machine's guildfs.ini (setup.hpp)
// tables [guild] root, [charter], [[founder]], [[seal]], [[peer]], [[user]] (Architecture §6.5)
// a peer needs a name, a host, a port and a capacity in bytes; unknown tables and keys and two peers
// at one address are errors, so a typo never silently means a default
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "charter/charter.hpp"
#include "registry/registry.hpp"
#include "setup.hpp"

namespace gfs{

// the guild file over `config`, this machine's guildfs.ini; in a guild with founders the charter's
// rules and formats replace it, and the file is refused unless the charter is sound and, with
// `sealed`, sealed by a quorum of its founders
[[nodiscard]] Result<GuildFile> parse_guild_file(std::string_view text, const GuildConfig &config = {},
                                                 bool sealed = true);
[[nodiscard]] Result<GuildFile> load_guild_file(const std::filesystem::path &path,
                                                const GuildConfig &config = {}, bool sealed = true);

// the [[seal]] block the founder whose identity file is `identity` adds to the guild file at
// `guild`, for its charter as it stands
[[nodiscard]] Result<std::string> seal_charter(const std::filesystem::path &guild,
                                               const std::string &identity);

}  // namespace gfs
